#include "LasagnaManagerClient.hpp"

#include <QJsonDocument>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTimer>

#include <memory>

namespace {

constexpr qsizetype kMaxOutputBytes = 4 * 1024 * 1024;

struct InvocationState {
    QPointer<QProcess> process;
    QByteArray stdoutBytes;
    QByteArray stderrBytes;
    LasagnaManagerClient::Callback callback;
    bool finished{false};
    bool outputOverflow{false};
};

void finish(
    const std::shared_ptr<InvocationState>& state,
    LasagnaManagerClient::Result result)
{
    if (state->finished)
        return;
    state->finished = true;
    auto callback = std::move(state->callback);
    if (state->process)
        state->process->deleteLater();
    callback(std::move(result));
}

}  // namespace

QString LasagnaManagerClient::executable()
{
    const QString configured = qEnvironmentVariable("LAS_MANAGER_EXECUTABLE").trimmed();
    if (!configured.isEmpty())
        return configured;
    return QStandardPaths::findExecutable(QStringLiteral("las_manager"));
}

void LasagnaManagerClient::invoke(
    QObject* owner,
    const QString& action,
    const QJsonObject& request,
    int timeoutMs,
    Callback callback)
{
    const QString program = executable();
    if (program.isEmpty()) {
        QTimer::singleShot(0, owner, [callback = std::move(callback)]() mutable {
            Result result;
            result.errorKind = QStringLiteral("unavailable");
            result.errorMessage = QStringLiteral(
                "las_manager was not found; set LAS_MANAGER_EXECUTABLE or add it to PATH");
            callback(std::move(result));
        });
        return;
    }

    auto state = std::make_shared<InvocationState>();
    state->callback = std::move(callback);
    auto* process = new QProcess(owner);
    state->process = process;
    process->setProcessChannelMode(QProcess::SeparateChannels);
    process->setProcessEnvironment(QProcessEnvironment::systemEnvironment());

    auto collect = [state](bool standardError) {
        if (!state->process || state->finished)
            return;
        QByteArray& target = standardError ? state->stderrBytes : state->stdoutBytes;
        target += standardError
            ? state->process->readAllStandardError()
            : state->process->readAllStandardOutput();
        if (target.size() > kMaxOutputBytes) {
            state->outputOverflow = true;
            state->process->kill();
        }
    };
    QObject::connect(process, &QProcess::readyReadStandardOutput, owner,
                     [collect]() { collect(false); });
    QObject::connect(process, &QProcess::readyReadStandardError, owner,
                     [collect]() { collect(true); });

    auto* timer = new QTimer(process);
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, owner, [state]() {
        if (!state->process || state->finished)
            return;
        state->process->kill();
        Result result;
        result.errorKind = QStringLiteral("timeout");
        result.errorMessage = QStringLiteral("las_manager machine request timed out");
        finish(state, std::move(result));
    });

    QObject::connect(
        process,
        qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
        owner,
        [state, collect](int exitCode, QProcess::ExitStatus exitStatus) {
            collect(false);
            collect(true);
            if (state->finished)
                return;
            Result result;
            if (state->outputOverflow) {
                result.errorKind = QStringLiteral("output_limit");
                result.errorMessage = QStringLiteral("las_manager output exceeded 4 MiB");
                finish(state, std::move(result));
                return;
            }
            QJsonParseError parseError;
            const auto document = QJsonDocument::fromJson(state->stdoutBytes, &parseError);
            if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
                result.errorKind = QStringLiteral("invalid_response");
                result.errorMessage = QStringLiteral(
                    "las_manager returned invalid JSON: %1").arg(parseError.errorString());
                result.errorDetails[QStringLiteral("exitCode")] = exitCode;
                result.errorDetails[QStringLiteral("crashed")] =
                    exitStatus == QProcess::CrashExit;
                result.errorDetails[QStringLiteral("stderr")] =
                    QString::fromUtf8(state->stderrBytes.left(8192));
                finish(state, std::move(result));
                return;
            }
            const QJsonObject envelope = document.object();
            if (envelope.value(QStringLiteral("schemaVersion")).toInt() != 1) {
                result.errorKind = QStringLiteral("unsupported_schema");
                result.errorMessage = QStringLiteral("unsupported las_manager response schema");
            } else if (envelope.value(QStringLiteral("ok")).toBool()) {
                result.ok = true;
                result.data = envelope.value(QStringLiteral("data")).toObject();
            } else {
                const QJsonObject error = envelope.value(QStringLiteral("error")).toObject();
                result.errorKind = error.value(QStringLiteral("kind")).toString();
                result.errorMessage = error.value(QStringLiteral("message")).toString();
                result.errorDetails = error.value(QStringLiteral("details")).toObject();
            }
            finish(state, std::move(result));
        });
    QObject::connect(process, &QProcess::errorOccurred, owner,
                     [state](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || state->finished)
            return;
        Result result;
        result.errorKind = QStringLiteral("unavailable");
        result.errorMessage = state->process
            ? state->process->errorString()
            : QStringLiteral("las_manager failed to start");
        finish(state, std::move(result));
    });

    const QString compactRequest = QString::fromUtf8(
        QJsonDocument(request).toJson(QJsonDocument::Compact));
    process->start(program, {QStringLiteral("machine"), action, compactRequest});
    timer->start(timeoutMs);
}
