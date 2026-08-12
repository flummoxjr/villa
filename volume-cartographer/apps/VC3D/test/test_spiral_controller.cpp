#include "SpiralController.hpp"
#include "SpiralArtifactCache.hpp"
#include "SpiralSshTunnel.hpp"
#include "VCSettings.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#include <cstring>

namespace {
class StubNetworkReply final : public QNetworkReply
{
public:
    StubNetworkReply(const QNetworkRequest& request, QByteArray body,
                     qint64 declaredSize, bool hangs, bool* aborted,
                     QObject* parent)
        : QNetworkReply(parent), _body(std::move(body)), _hangs(hangs),
          _aborted(aborted)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(QNetworkAccessManager::GetOperation);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        setHeader(QNetworkRequest::ContentLengthHeader, declaredSize);
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        QTimer::singleShot(0, this, [this]() {
            if (_wasAborted) return;
            if (!_body.isEmpty()) emit readyRead();
            if (!_hangs) {
                setFinished(true);
                emit finished();
            }
        });
    }

    void abort() override
    {
        if (_wasAborted || isFinished()) return;
        _wasAborted = true;
        if (_aborted) *_aborted = true;
        setError(QNetworkReply::OperationCanceledError,
                 QStringLiteral("cancelled"));
        setFinished(true);
        emit finished();
    }

    qint64 bytesAvailable() const override
    {
        return _body.size() - _offset + QNetworkReply::bytesAvailable();
    }

protected:
    qint64 readData(char* data, qint64 maximum) override
    {
        const qint64 remaining = _body.size() - _offset;
        if (remaining <= 0) return isFinished() ? -1 : 0;
        const qint64 count = qMin(maximum, remaining);
        std::memcpy(data, _body.constData() + _offset,
                    static_cast<std::size_t>(count));
        _offset += count;
        return count;
    }

private:
    QByteArray _body;
    qint64 _offset = 0;
    bool _hangs = false;
    bool _wasAborted = false;
    bool* _aborted = nullptr;
};

class StubNetworkAccessManager final : public QNetworkAccessManager
{
public:
    StubNetworkAccessManager(QByteArray manifest, QByteArray filePrefix,
                             QObject* parent = nullptr)
        : QNetworkAccessManager(parent), _manifest(std::move(manifest)),
          _filePrefix(std::move(filePrefix)) {}

    bool fileRequested = false;
    bool fileAborted = false;

protected:
    QNetworkReply* createRequest(Operation operation,
                                 const QNetworkRequest& request,
                                 QIODevice* outgoingData) override
    {
        Q_UNUSED(operation);
        Q_UNUSED(outgoingData);
        if (request.url().path().endsWith(QStringLiteral("/manifest"))) {
            return new StubNetworkReply(request, _manifest, _manifest.size(),
                                        false, nullptr, this);
        }
        fileRequested = true;
        return new StubNetworkReply(request, _filePrefix, 1024, true,
                                    &fileAborted, this);
    }

private:
    QByteArray _manifest;
    QByteArray _filePrefix;
};
} // namespace

class SpiralControllerTest final : public QObject
{
    Q_OBJECT
private slots:
    void operationIdsAndCursorAreStable()
    {
        SpiralController controller;
        qint64 previousCursor = controller.latestEventCursor();
        for (int index = 0; index < 600; ++index) {
            const QString id = controller.disconnectFromService();
            QVERIFY(id.startsWith(QStringLiteral("spiral-op-")));
            const QJsonObject operation = controller.operation(id);
            QCOMPARE(operation.value(QStringLiteral("state")).toString(),
                     QStringLiteral("succeeded"));
            QVERIFY(controller.latestEventCursor() > previousCursor);
            previousCursor = controller.latestEventCursor();
        }

        const QJsonObject status = controller.status();
        QVERIFY(status.value(QStringLiteral("eventCount")).toInteger() <= 1024);
        QVERIFY(status.value(QStringLiteral("eventBytes")).toInteger()
                <= 8 * 1024 * 1024);
        QVERIFY(controller.operations().size() <= 128);

        const QJsonObject overrun = controller.events(0, 200);
        QVERIFY(overrun.value(QStringLiteral("cursorReset")).toBool());
        QVERIFY(overrun.value(QStringLiteral("dropped")).toInteger() > 0);
        QCOMPARE(overrun.value(QStringLiteral("events")).toArray().size(), 200);
        const qint64 next = overrun.value(QStringLiteral("nextCursor")).toInteger();
        const QJsonObject continuation = controller.events(next, 200);
        QVERIFY(continuation.value(QStringLiteral("nextCursor")).toInteger() > next);
    }

    void credentialsAreReferencesAndNeverReflected()
    {
        SpiralController controller;
        const QByteArray secret("SPIRAL-TEST-SECRET-DO-NOT-LEAK");
        qputenv("VC3D_SPIRAL_TEST_KEY", secret);
        QString error;
        int code = 0;
        const QString id = controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("direct")},
             {QStringLiteral("endpoint"), QStringLiteral("http://127.0.0.1:1")},
             {QStringLiteral("credentialSource"), QStringLiteral("environment")},
             {QStringLiteral("credentialRef"), QStringLiteral("VC3D_SPIRAL_TEST_KEY")}},
            &error, &code);
        QVERIFY(!id.isEmpty());

        QJsonObject all{{QStringLiteral("status"), controller.status()},
                        {QStringLiteral("events"), controller.events(0, 200)},
                        {QStringLiteral("operation"), controller.operation(id)}};
        const QByteArray bytes = QJsonDocument(all).toJson(QJsonDocument::Compact);
        QVERIFY(!bytes.contains(secret));
        QVERIFY(!bytes.contains("VC3D_SPIRAL_TEST_KEY"));
        qunsetenv("VC3D_SPIRAL_TEST_KEY");
    }

    void unsafeConnectionInputsAreRejected()
    {
        SpiralController controller;
        QString error;
        int code = 0;
        QVERIFY(controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("direct")},
             {QStringLiteral("endpoint"),
              QStringLiteral("https://user:secret@example.test/api?key=secret#fragment")}},
            &error, &code).isEmpty());
        QCOMPARE(code, -32602);

        error.clear();
        QVERIFY(controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("direct")},
             {QStringLiteral("endpoint"), QStringLiteral("https://example.test")},
             {QStringLiteral("credentialSource"), QStringLiteral("environment")},
             {QStringLiteral("credentialRef"), QStringLiteral("raw-secret-value!")}},
            &error, &code).isEmpty());
        QCOMPARE(code, -32602);
        QVERIFY(!error.contains(QStringLiteral("raw-secret-value")));

        error.clear();
        QVERIFY(controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("direct")},
             {QStringLiteral("endpoint"), QStringLiteral("https://example.test")},
             {QStringLiteral("datasetRoot"), QStringLiteral("/not-valid-in-direct")}},
            &error, &code).isEmpty());
        QCOMPARE(code, -32602);

        error.clear();
        QVERIFY(controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("local")},
             {QStringLiteral("datasetRoot"), QStringLiteral("relative/path")}},
            &error, &code).isEmpty());
        QCOMPARE(code, -32007);

        error.clear();
        QVERIFY(controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("ssh")},
             {QStringLiteral("sshDestination"),
              QStringLiteral("-oProxyCommand=touch /tmp/vc3d-injected")},
             {QStringLiteral("remoteServicePort"), 8765}},
            &error, &code).isEmpty());
        QCOMPARE(code, -32602);
        QVERIFY(!error.contains(QStringLiteral("ProxyCommand")));

        error.clear();
        QVERIFY(controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("ssh")},
             {QStringLiteral("sshDestination"), QStringLiteral(" gpu-host")},
             {QStringLiteral("remoteServicePort"), 8765}},
            &error, &code).isEmpty());
        QCOMPARE(code, -32602);
    }

    void savedAndLowLevelDirectProfilesRejectSecretBearingEndpoints()
    {
        const QList<QUrl> unsafeEndpoints{
            QUrl(QStringLiteral("ftp://example.test")),
            QUrl(QStringLiteral("https://user:secret@example.test")),
            QUrl(QStringLiteral("https://example.test?token=secret")),
            QUrl(QStringLiteral("https://example.test#secret")),
        };
        for (const QUrl& endpoint : unsafeEndpoints) {
            QVERIFY(!SpiralServiceManager::isSafeDirectEndpoint(endpoint));

            SpiralServiceProfile profile;
            profile.id = QStringLiteral("unsafe-direct");
            profile.baseUrl = endpoint;
            profile.apiKey = QStringLiteral("must-not-leak");

            SpiralController controller;
            const QString operationId = controller.connectToService(profile);
            const QJsonObject operation = controller.operation(operationId);
            QCOMPARE(operation.value(QStringLiteral("state")).toString(),
                     QStringLiteral("failed"));
            QVERIFY(!QJsonDocument(operation).toJson(QJsonDocument::Compact)
                         .contains("must-not-leak"));

            SpiralServiceManager manager;
            manager.connectToService(profile);
            QCOMPARE(manager.connectionState(),
                     SpiralServiceManager::ConnectionState::Failed);
        }
        QVERIFY(SpiralServiceManager::isSafeDirectEndpoint(
            QUrl(QStringLiteral("https://example.test/api"))));
    }

    void sshDestinationsRejectOpenSshOptionInjection()
    {
        for (const QString& destination : {
                 QStringLiteral("gpu-host"),
                 QStringLiteral("user@example.test"),
                 QStringLiteral("user_name@10.0.0.4"),
                 QStringLiteral("[2001:db8::1]"),
             }) {
            QVERIFY2(SpiralSshTunnel::isSafeDestination(destination),
                     qPrintable(destination));
        }
        for (const QString& destination : {
                 QStringLiteral("-oProxyCommand=touch /tmp/vc3d-injected"),
                 QStringLiteral("user@-oProxyCommand=calc"),
                 QStringLiteral("host -oProxyCommand=calc"),
                 QStringLiteral("host\nProxyCommand calc"),
                 QStringLiteral("host/path"),
                 QStringLiteral(" user@example.test"),
             }) {
            QVERIFY2(!SpiralSshTunnel::isSafeDestination(destination),
                     qPrintable(destination));
        }

        SpiralSshTunnel tunnel;
        QSignalSpy failures(&tunnel, &SpiralSshTunnel::failed);
        tunnel.start(QStringLiteral("-oProxyCommand=touch /tmp/vc3d-injected"), 8765);
        QCOMPARE(failures.size(), 1);
        QVERIFY(!tunnel.isRunning());

        bool callbackCalled = false;
        QString callbackError;
        tunnel.readRemoteFile(
            QStringLiteral("-oProxyCommand=touch /tmp/vc3d-injected"),
            QStringLiteral("ignored"),
            [&](const QString& contents, const QString& error) {
                callbackCalled = true;
                QVERIFY(contents.isEmpty());
                callbackError = error;
            });
        QVERIFY(callbackCalled);
        QVERIFY(!callbackError.isEmpty());
    }

    void unsafeSavedSshProfilesAreRejectedBeforeLaunch()
    {
        QTemporaryDir configDir;
        QVERIFY(configDir.isValid());
        const QByteArray previousConfigDir = qgetenv("VC3D_CONFIG_DIR");
        qputenv("VC3D_CONFIG_DIR", configDir.path().toUtf8());
        {
            QSettings settings(vc3d::settingsFilePath(), QSettings::IniFormat);
            SpiralServiceProfile profile;
            profile.id = QStringLiteral("unsafe-ssh");
            profile.name = QStringLiteral("Unsafe test profile");
            profile.transport = SpiralServiceProfile::Transport::SshTunnel;
            profile.sshDestination = QStringLiteral("-oProxyCommand=touch /tmp/vc3d-injected");
            profile.remoteServicePort = 8765;
            profile.save(settings);
            settings.setValue(QStringLiteral("spiral/profile_ids"),
                              QStringList{profile.id});
            settings.sync();
        }

        SpiralController controller;
        QString error;
        int code = 0;
        QVERIFY(controller.connectFromRequest(
            {{QStringLiteral("profileId"), QStringLiteral("unsafe-ssh")}},
            &error, &code).isEmpty());
        QCOMPARE(code, -32602);
        QVERIFY(error.contains(QStringLiteral("invalid SSH")));
        QVERIFY(controller.status().value(QStringLiteral("activeOperations"))
                    .toArray().isEmpty());

        SpiralServiceProfile directProfile;
        directProfile.id = QStringLiteral("gui-unsafe-ssh");
        directProfile.transport = SpiralServiceProfile::Transport::SshTunnel;
        directProfile.sshDestination =
            QStringLiteral("-oProxyCommand=touch /tmp/vc3d-injected");
        directProfile.remoteServicePort = 8765;
        const QString operationId = controller.connectToService(directProfile);
        QCOMPARE(controller.operation(operationId).value(QStringLiteral("state")).toString(),
                 QStringLiteral("failed"));
        QCOMPARE(controller.connectionState(),
                 SpiralServiceManager::ConnectionState::Disconnected);

        // The low-level service manager retains the same validation as a final
        // defense for non-controller callers and must fail before it asks the
        // tunnel to read the remote credential file.
        SpiralServiceManager manager;
        manager.connectToService(directProfile);
        QCOMPARE(manager.connectionState(),
                 SpiralServiceManager::ConnectionState::Failed);

        if (previousConfigDir.isEmpty()) qunsetenv("VC3D_CONFIG_DIR");
        else qputenv("VC3D_CONFIG_DIR", previousConfigDir);
    }

    void irrelevantCredentialReferencesAreRejected()
    {
        QTemporaryDir dataset;
        QVERIFY(dataset.isValid());
        SpiralController controller;
        QString error;
        int code = 0;

        const QList<QJsonObject> requests{
            {{QStringLiteral("mode"), QStringLiteral("local")},
             {QStringLiteral("datasetRoot"), dataset.path()},
             {QStringLiteral("credentialRef"), QStringLiteral("IGNORED_KEY")}},
            {{QStringLiteral("mode"), QStringLiteral("direct")},
             {QStringLiteral("endpoint"), QStringLiteral("https://example.test")},
             {QStringLiteral("credentialSource"), QStringLiteral("default")},
             {QStringLiteral("credentialRef"), QStringLiteral("IGNORED_KEY")}},
            {{QStringLiteral("mode"), QStringLiteral("ssh")},
             {QStringLiteral("sshDestination"), QStringLiteral("gpu-host")},
             {QStringLiteral("remoteServicePort"), 8765},
             {QStringLiteral("credentialSource"), QStringLiteral("ssh_auto")},
             {QStringLiteral("credentialRef"), QStringLiteral("IGNORED_KEY")}},
        };
        for (const QJsonObject& request : requests) {
            error.clear();
            QVERIFY(controller.connectFromRequest(request, &error, &code).isEmpty());
            QCOMPARE(code, -32602);
            QVERIFY(error.contains(QStringLiteral("credentialRef")));
        }
        QVERIFY(controller.status().value(QStringLiteral("activeOperations"))
                    .toArray().isEmpty());
    }

    void forcedDisconnectFinalizesActiveOperations()
    {
        SpiralController controller;
        QTemporaryDir output;
        QVERIFY(output.isValid());
        qputenv("VC3D_SPIRAL_TEST_KEY", "test-only-key");
        QString error;
        int code = 0;
        const QString connectId = controller.connectFromRequest(
            {{QStringLiteral("mode"), QStringLiteral("direct")},
             {QStringLiteral("endpoint"), QStringLiteral("http://127.0.0.1:1")},
             {QStringLiteral("credentialSource"), QStringLiteral("environment")},
             {QStringLiteral("credentialRef"), QStringLiteral("VC3D_SPIRAL_TEST_KEY")}},
            &error, &code);
        QVERIFY(!connectId.isEmpty());
        QCOMPARE(controller.status().value(QStringLiteral("connectionEpoch")).toInteger(), 1);

        const QString destination = output.filePath(QStringLiteral("checkpoint.pt"));
        QFile partial(destination + QStringLiteral(".part"));
        QVERIFY(partial.open(QIODevice::WriteOnly));
        QVERIFY(partial.write("incomplete") > 0);
        partial.close();
        const QString downloadId = controller.startOperation(
            QStringLiteral("checkpoint_download"), true,
            {{QStringLiteral("localPath"), destination}});

        QStringList lifecycle;
        connect(&controller, &SpiralController::connectionStateChanged,
                &controller, [&lifecycle](SpiralServiceManager::ConnectionState state,
                                          const QString&) {
                    if (state == SpiralServiceManager::ConnectionState::Disconnected)
                        lifecycle.append(QStringLiteral("disconnected"));
                });
        connect(&controller, &SpiralController::operationChanged,
                &controller, [&lifecycle, downloadId](const QJsonObject& operation) {
                    if (operation.value(QStringLiteral("operationId")).toString() == downloadId
                        && operation.value(QStringLiteral("state")).toString()
                            == QLatin1String("cancelled"))
                        lifecycle.append(QStringLiteral("download-cancelled"));
                });

        QVERIFY(controller.disconnectFromRequest(false, &error, &code).isEmpty());
        QCOMPARE(code, -32010);
        const QString disconnectId =
            controller.disconnectFromRequest(true, &error, &code);
        QVERIFY(!disconnectId.isEmpty());
        QCOMPARE(controller.operation(connectId).value(QStringLiteral("state")).toString(),
                 QStringLiteral("cancelled"));
        QCOMPARE(controller.operation(connectId).value(QStringLiteral("result")).toObject()
                     .value(QStringLiteral("detachedRemoteWorkMayContinue")).toBool(),
                 false);
        QCOMPARE(controller.operation(downloadId).value(QStringLiteral("state")).toString(),
                 QStringLiteral("cancelled"));
        QVERIFY(!QFileInfo::exists(destination + QStringLiteral(".part")));
        QVERIFY(lifecycle.indexOf(QStringLiteral("disconnected")) >= 0);
        QVERIFY(lifecycle.indexOf(QStringLiteral("download-cancelled"))
                > lifecycle.indexOf(QStringLiteral("disconnected")));
        QCOMPARE(controller.operation(disconnectId).value(QStringLiteral("state")).toString(),
                 QStringLiteral("succeeded"));
        QVERIFY(controller.status().value(QStringLiteral("activeOperations")).toArray().isEmpty());
        qunsetenv("VC3D_SPIRAL_TEST_KEY");
    }

    void acceptedFastRunCompletesWithoutObservedRunningState()
    {
        SpiralController controller;
        const QString id = controller.startOperation(
            QStringLiteral("run"), true,
            {{QStringLiteral("iterations"), 1}});
        controller._runOperation = id;
        controller._runObserved = false;
        controller._runAccepted = false;
        controller._runTargetIteration = -1;

        controller.resolveManagerCommand(
            QStringLiteral("run"),
            {{QStringLiteral("accepted"), true},
             {QStringLiteral("state"), QStringLiteral("Idle")},
             {QStringLiteral("current_iteration"), 18},
             {QStringLiteral("target_iteration"), 18},
             {QStringLiteral("generation"), 7}},
            {});

        QCOMPARE(controller.operation(id).value(QStringLiteral("state")).toString(),
                 QStringLiteral("succeeded"));
        QVERIFY(controller._runOperation.isEmpty());
    }

    void acceptedRunDoesNotCompleteFromAnOlderIdleSnapshot()
    {
        SpiralController controller;
        const QString id = controller.startOperation(
            QStringLiteral("run"), true,
            {{QStringLiteral("iterations"), 5}});
        controller._runOperation = id;
        controller._runObserved = false;
        controller._runAccepted = false;
        controller._runTargetIteration = -1;

        controller.resolveManagerCommand(
            QStringLiteral("run"),
            {{QStringLiteral("accepted"), true},
             {QStringLiteral("state"), QStringLiteral("Idle")},
             {QStringLiteral("current_iteration"), 10},
             {QStringLiteral("target_iteration"), 15},
             {QStringLiteral("generation"), 11}},
            {});
        QCOMPARE(controller.operation(id).value(QStringLiteral("state")).toString(),
                 QStringLiteral("running"));

        controller.handleSessionStatus(
            {{QStringLiteral("state"), QStringLiteral("Running")},
             {QStringLiteral("current_iteration"), 11},
             {QStringLiteral("target_iteration"), 15},
             {QStringLiteral("generation"), 12}});
        QCOMPARE(controller.operation(id).value(QStringLiteral("state")).toString(),
                 QStringLiteral("running"));
    }

    void artifactCancellationAbortsReplyAndRemovesActivePartial()
    {
        const QByteArray payload(1024, 'x');
        const QByteArray digest =
            QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex();
        const QJsonObject manifest{
            {QStringLiteral("schema_version"), 1},
            {QStringLiteral("kind"), QStringLiteral("spiral-preview")},
            {QStringLiteral("entry_point"), QStringLiteral("preview.json")},
            {QStringLiteral("files"), QJsonArray{QJsonObject{
                {QStringLiteral("name"), QStringLiteral("preview.json")},
                {QStringLiteral("size"), payload.size()},
                {QStringLiteral("sha256"), QString::fromLatin1(digest)},
            }}},
        };
        QTemporaryDir cacheDirectory;
        QVERIFY(cacheDirectory.isValid());
        StubNetworkAccessManager network(
            QJsonDocument(manifest).toJson(QJsonDocument::Compact),
            payload.left(128));
        SpiralArtifactCache cache(cacheDirectory.path(), nullptr);
        const QString fingerprint = QStringLiteral("cancel-test-")
            + QString::number(QDateTime::currentMSecsSinceEpoch());
        cache.setEndpoint(
            fingerprint, &network,
            [&](const QString& path, int timeoutMs) {
                QNetworkRequest request(QUrl(QStringLiteral("http://stub.test") + path));
                request.setTransferTimeout(timeoutMs);
                return request;
            });
        bool callbackCalled = false;
        QString callbackError;
        cache.fetchArtifact(
            QStringLiteral("session"), QStringLiteral("artifact"),
            [&](const QString&, const QString& error, bool) {
                callbackCalled = true;
                callbackError = error;
            });
        QTRY_VERIFY_WITH_TIMEOUT(network.fileRequested || callbackCalled, 2000);
        QVERIFY2(network.fileRequested, qPrintable(callbackError));

        const QString partialDirectory =
            QDir(cache.cacheRoot()).filePath(
                fingerprint + QStringLiteral("/session/artifact.partial"));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(partialDirectory), 1000);
        cache.cancelInFlight();
        QVERIFY(network.fileAborted);
        QVERIFY(!QFileInfo::exists(partialDirectory));
        QVERIFY(!callbackCalled);
        QDir(QDir(cache.cacheRoot()).filePath(fingerprint)).removeRecursively();
    }

    void artifactCacheRejectsEscapingIdsAndPortablePathHazards()
    {
        QTemporaryDir cacheDirectory;
        QVERIFY(cacheDirectory.isValid());
        StubNetworkAccessManager network({}, {});
        SpiralArtifactCache cache(cacheDirectory.path(), nullptr);
        cache.setEndpoint(
            QStringLiteral("safe-endpoint"), &network,
            [&](const QString& path, int timeoutMs) {
                QNetworkRequest request(
                    QUrl(QStringLiteral("http://stub.test") + path));
                request.setTransferTimeout(timeoutMs);
                return request;
            });

        for (const auto& ids : {
                 qMakePair(QStringLiteral(".."), QStringLiteral("artifact")),
                 qMakePair(QStringLiteral("session"), QStringLiteral(".")),
                 qMakePair(QStringLiteral("session"), QStringLiteral("/absolute")),
             }) {
            bool called = false;
            QString error;
            cache.fetchArtifact(
                ids.first, ids.second,
                [&](const QString&, const QString& value, bool) {
                    called = true;
                    error = value;
                });
            QVERIFY(called);
            QVERIFY(error.contains(QStringLiteral("Malformed")));
        }

        // A hostile service session id must not let pruning walk outside the
        // endpoint cache directory.
        const QString sentinel = cacheDirectory.filePath(QStringLiteral("sentinel"));
        QFile file(sentinel);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("keep");
        file.close();
        cache.pruneSession(QStringLiteral(".."), 0, {});
        QVERIFY(QFileInfo::exists(sentinel));
    }

    void artifactManifestRejectsOverflowAndCrossPlatformUnsafePaths()
    {
        const QString digest(64, QLatin1Char('0'));
        const QList<QJsonObject> manifests{
            {{QStringLiteral("schema_version"), 1},
             {QStringLiteral("kind"), QStringLiteral("spiral-preview")},
             {QStringLiteral("entry_point"), QStringLiteral("C:/escape.json")},
             {QStringLiteral("files"), QJsonArray{QJsonObject{
                  {QStringLiteral("name"), QStringLiteral("C:/escape.json")},
                  {QStringLiteral("size"), 1},
                  {QStringLiteral("sha256"), digest}}}}},
            {{QStringLiteral("schema_version"), 1},
             {QStringLiteral("kind"), QStringLiteral("spiral-preview")},
             {QStringLiteral("entry_point"), QStringLiteral("encoded%2Fescape.json")},
             {QStringLiteral("files"), QJsonArray{QJsonObject{
                  {QStringLiteral("name"), QStringLiteral("encoded%2Fescape.json")},
                  {QStringLiteral("size"), 1},
                  {QStringLiteral("sha256"), digest}}}}},
            {{QStringLiteral("schema_version"), 1},
             {QStringLiteral("kind"), QStringLiteral("spiral-preview")},
             {QStringLiteral("entry_point"), QStringLiteral("preview.json")},
             {QStringLiteral("files"), QJsonArray{
                  QJsonObject{{QStringLiteral("name"), QStringLiteral("preview.json")},
                              {QStringLiteral("size"), 64LL * 1024 * 1024 * 1024},
                              {QStringLiteral("sha256"), digest}},
                  QJsonObject{{QStringLiteral("name"), QStringLiteral("extra.json")},
                              {QStringLiteral("size"), 1},
                              {QStringLiteral("sha256"), digest}}}}},
            {{QStringLiteral("schema_version"), 1},
             {QStringLiteral("kind"), QStringLiteral("spiral-preview")},
             {QStringLiteral("entry_point"), QStringLiteral("missing.json")},
             {QStringLiteral("files"), QJsonArray{QJsonObject{
                  {QStringLiteral("name"), QStringLiteral("preview.json")},
                  {QStringLiteral("size"), 1},
                  {QStringLiteral("sha256"), digest}}}}},
            {{QStringLiteral("schema_version"), 1},
             {QStringLiteral("kind"), QStringLiteral("spiral-preview")},
             {QStringLiteral("entry_point"), QStringLiteral("model.pt")},
             {QStringLiteral("files"), QJsonArray{QJsonObject{
                  {QStringLiteral("name"), QStringLiteral("model.pt")},
                  {QStringLiteral("size"), 1},
                  {QStringLiteral("sha256"), digest}}}}},
            {{QStringLiteral("schema_version"), 1},
             {QStringLiteral("kind"), QStringLiteral("spiral-preview")},
             {QStringLiteral("entry_point"), QStringLiteral("preview.json")},
             {QStringLiteral("files"), QJsonArray{
                  QJsonObject{{QStringLiteral("name"), QStringLiteral("preview.json")},
                              {QStringLiteral("size"), 1},
                              {QStringLiteral("sha256"), digest}},
                  QJsonObject{{QStringLiteral("name"), QStringLiteral("preview.json/child")},
                              {QStringLiteral("size"), 1},
                              {QStringLiteral("sha256"), digest}}}}},
        };

        int index = 0;
        for (const QJsonObject& manifest : manifests) {
            QTemporaryDir cacheDirectory;
            QVERIFY(cacheDirectory.isValid());
            StubNetworkAccessManager network(
                QJsonDocument(manifest).toJson(QJsonDocument::Compact), {});
            SpiralArtifactCache cache(cacheDirectory.path(), nullptr);
            cache.setEndpoint(
                QStringLiteral("manifest-test-%1").arg(index++), &network,
                [&](const QString& path, int timeoutMs) {
                    QNetworkRequest request(
                        QUrl(QStringLiteral("http://stub.test") + path));
                    request.setTransferTimeout(timeoutMs);
                    return request;
                });
            bool called = false;
            QString error;
            cache.fetchArtifact(
                QStringLiteral("session"), QStringLiteral("artifact"),
                [&](const QString&, const QString& value, bool) {
                    called = true;
                    error = value;
                });
            QTRY_VERIFY_WITH_TIMEOUT(called, 1000);
            QVERIFY(!error.isEmpty());
            QVERIFY(!network.fileRequested);
        }
    }

    void clientTransfersAreSerializedBeforeLaunch()
    {
        SpiralController controller;
        const QString upload = controller.startOperation(
            QStringLiteral("input_upload"), true,
            {{QStringLiteral("inputId"), QStringLiteral("one")}});
        QVERIFY(controller.hasActiveClientTransferOperation());
        const int operationCount = controller.operations().size();
        QVERIFY(controller.downloadCheckpoint(
                    QStringLiteral("/tmp/should-not-start"))
                    .isEmpty());
        QCOMPARE(controller.operations().size(), operationCount);
        controller.finishOperation(upload, QStringLiteral("cancelled"));
        QVERIFY(!controller.hasActiveClientTransferOperation());
    }

    void concurrentConnectionAttemptsAreRejected()
    {
        SpiralController controller;
        qputenv("VC3D_SPIRAL_TEST_KEY", "test-only-key");
        QString error;
        int code = 0;
        const QJsonObject request{
            {QStringLiteral("mode"), QStringLiteral("direct")},
            {QStringLiteral("endpoint"), QStringLiteral("http://127.0.0.1:1")},
            {QStringLiteral("credentialSource"), QStringLiteral("environment")},
            {QStringLiteral("credentialRef"), QStringLiteral("VC3D_SPIRAL_TEST_KEY")},
        };
        const QString first = controller.connectFromRequest(request, &error, &code);
        QVERIFY(!first.isEmpty());

        error.clear();
        QVERIFY(controller.connectFromRequest(request, &error, &code).isEmpty());
        QCOMPARE(code, -32004);
        QVERIFY(error.contains(QStringLiteral("already running")));

        error.clear();
        QVERIFY(controller.reconnectFromRequest(&error, &code).isEmpty());
        QCOMPARE(code, -32004);
        QCOMPARE(controller.status().value(QStringLiteral("activeOperations"))
                     .toArray().size(), 1);
        qunsetenv("VC3D_SPIRAL_TEST_KEY");
    }

    void guiDisconnectDoesNotOrphanConnectionOperations()
    {
        SpiralController controller;
        qputenv("VC3D_SPIRAL_TEST_KEY", "test-only-key");
        const QJsonObject request{
            {QStringLiteral("mode"), QStringLiteral("direct")},
            {QStringLiteral("endpoint"), QStringLiteral("http://127.0.0.1:1")},
            {QStringLiteral("credentialSource"), QStringLiteral("environment")},
            {QStringLiteral("credentialRef"), QStringLiteral("VC3D_SPIRAL_TEST_KEY")},
        };
        QString error;
        int code = 0;
        const QString first = controller.connectFromRequest(request, &error, &code);
        QVERIFY(!first.isEmpty());

        const QString disconnect = controller.disconnectFromService();
        QCOMPARE(controller.operation(first).value(QStringLiteral("state")).toString(),
                 QStringLiteral("cancelled"));
        QCOMPARE(controller.operation(first).value(QStringLiteral("result")).toObject()
                     .value(QStringLiteral("reason")).toString(),
                 QStringLiteral("disconnected"));
        QCOMPARE(controller.operation(disconnect).value(QStringLiteral("state")).toString(),
                 QStringLiteral("succeeded"));

        const QString second = controller.connectFromRequest(request, &error, &code);
        QVERIFY2(!second.isEmpty(), qPrintable(error));
        QVERIFY(second != first);
        controller.disconnectFromService();
        QCOMPARE(controller.operation(second).value(QStringLiteral("state")).toString(),
                 QStringLiteral("cancelled"));
        QVERIFY(controller.status().value(QStringLiteral("activeOperations"))
                    .toArray().isEmpty());
        qunsetenv("VC3D_SPIRAL_TEST_KEY");
    }

    void reconnectRetainsItsPublicOperationKind()
    {
        SpiralController controller;
        qputenv("VC3D_SPIRAL_TEST_KEY", "test-only-key");
        const QJsonObject request{
            {QStringLiteral("mode"), QStringLiteral("direct")},
            {QStringLiteral("endpoint"), QStringLiteral("http://127.0.0.1:1")},
            {QStringLiteral("credentialSource"), QStringLiteral("environment")},
            {QStringLiteral("credentialRef"), QStringLiteral("VC3D_SPIRAL_TEST_KEY")},
        };
        QString error;
        int code = 0;
        const QString first = controller.connectFromRequest(request, &error, &code);
        QVERIFY(!first.isEmpty());
        controller.disconnectFromService();

        const QString reconnected = controller.reconnectFromRequest(&error, &code);
        QVERIFY2(!reconnected.isEmpty(), qPrintable(error));
        QCOMPARE(controller.operation(reconnected).value(QStringLiteral("kind")).toString(),
                 QStringLiteral("reconnect"));
        controller.disconnectFromService();
        qunsetenv("VC3D_SPIRAL_TEST_KEY");
    }
};

QTEST_GUILESS_MAIN(SpiralControllerTest)
#include "test_spiral_controller.moc"
