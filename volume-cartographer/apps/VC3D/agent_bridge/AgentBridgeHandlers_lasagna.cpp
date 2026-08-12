#include "agent_bridge/AgentBridgeServer.hpp"
#include "agent_bridge/AgentBridgeInternal.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFutureWatcher>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMdiSubWindow>
#include <QPixmap>
#include <QPointF>
#include <QTabWidget>
#include <QTimer>
#include <QVector3D>
#include <QWidget>
#include <QtConcurrent>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>

#include "CWindow.hpp"
#include "AxisAlignedSliceController.hpp"
#include "CState.hpp"
#include "LasagnaServiceManager.hpp"
#include "LasagnaManagerClient.hpp"
#include "LineAnnotationController.hpp"
#include "LineAnnotationDialog.hpp"
#include "MenuActionController.hpp"
#include "RemoteVolumeCachePaths.hpp"
#include "VolumeAttachmentController.hpp"
#include "OpenDataCoordinateIdentity.hpp"
#include "OpenDataLasagna.hpp"
#include "OpenDataManifest.hpp"
#include "OpenDataSampleProject.hpp"
#include "OpenDataSegmentCache.hpp"
#include "SeedingWidget.hpp"
#include "SegmentationCommandHandler.hpp"
#include "SurfacePanelController.hpp"
#include "CommandLineToolRunner.hpp"
#include "ViewerManager.hpp"
#include "segmentation/SegmentationModule.hpp"
#include "segmentation/SegmentationPushPullConfig.hpp"
#include "segmentation/SegmentationWidget.hpp"
#include "segmentation/tools/SegmentationPushPullTool.hpp"
#include "segmentation/panels/SegmentationLasagnaPanel.hpp"
#include "segmentation/growth/SegmentationGrowth.hpp"
#include "segmentation/growth/SegmentationGrower.hpp"
#include "volume_viewers/CChunkedVolumeViewer.hpp"
#include "volume_viewers/VolumeViewerBase.hpp"

#include "vc/core/types/Segmentation.hpp"
#include "vc/core/types/Volume.hpp"
#include "vc/core/types/VolumePkg.hpp"
#include "vc/core/util/RemoteUrl.hpp"
#include "vc/ui/VCCollection.hpp"


// --- Lasagna RPCs + workspace switching ---

namespace {

int managerErrorCode(const LasagnaManagerClient::Result& result)
{
    if (result.errorKind == QLatin1String("invalid_params") ||
        result.errorKind == QLatin1String("ValueError"))
        return -32602;
    if (result.errorKind == QLatin1String("unavailable") ||
        result.errorKind == QLatin1String("FileNotFoundError"))
        return -32006;
    if (result.errorKind == QLatin1String("unknown_action") ||
        result.errorKind == QLatin1String("artifact_missing"))
        return -32007;
    if (result.errorKind == QLatin1String("invalid_state") ||
        result.errorKind == QLatin1String("unsupported_schema"))
        return -32009;
    return -32005;
}

struct BridgeLasagnaAttachTaskResult {
    QString error;
    std::vector<VolumePkg::PreparedVolumeAttachment> volumes;
    std::vector<std::string> manifestTags;
    std::string sourceVolumeId;
};

struct CatalogManifestMatch {
    QString canonicalLocation;
    QJsonObject managedSource;
    bool fiberInference = false;
};

std::optional<CatalogManifestMatch> catalogManifestMatch(
    const vc3d::opendata::OpenDataManifest& manifest,
    const QString& requested)
{
    const auto match = vc3d::opendata::matchOpenDataLasagnaManifest(
        manifest, requested.toStdString());
    if (!match)
        return std::nullopt;
    const auto spec = vc::parseRemoteVolumeSpec(match->sourceVolumeLocation);
    const int level = match->info.sourceCoordinateLevel;
    std::string portable = spec.sourceUrl;
    if (level > 0)
        portable += "#vc-base-scale=" + std::to_string(level);
    QJsonObject coordinate{
        {"sampleId", QString::fromStdString(match->info.sampleId)},
        {"volumeId", QString::fromStdString(match->info.volumeId)},
        {"longId", QString::fromStdString(match->sourceVolumeLongId)},
        {"sourceLocator", QString::fromStdString(spec.sourceUrl)},
        {"portableLocator", QString::fromStdString(portable)},
        {"sourceLevel", level},
        {"coordinateScaleFactor", qint64{1} << level},
        {"coordinateSpace", QString::fromStdString(
            match->info.sampleId + "/" + match->info.volumeId + "@L" +
            std::to_string(level))},
    };
    if (match->originalVoxelSizeUm) {
        coordinate["originalVoxelSizeUm"] = *match->originalVoxelSizeUm;
        coordinate["effectiveVoxelSizeUm"] =
            *match->originalVoxelSizeUm * static_cast<double>(qint64{1} << level);
    }
    QJsonArray manifestTags{
        QStringLiteral("open-data"),
        QString::fromLatin1(vc3d::opendata::kOpenDataLasagnaEntryTag),
        QStringLiteral("vc-open-data-sample-id:%1").arg(
            QString::fromStdString(match->info.sampleId)),
        QStringLiteral("vc-open-data-volume-id:%1").arg(
            QString::fromStdString(match->info.volumeId)),
        QString::fromStdString(
            std::string(vc3d::opendata::kOpenDataLasagnaArtifactTagPrefix) +
            match->info.artifactUrl),
    };
    if (!match->info.modelId.empty()) {
        manifestTags.append(QString::fromStdString(
            std::string(vc3d::opendata::kOpenDataLasagnaModelTagPrefix) +
            match->info.modelId));
    }
    return CatalogManifestMatch{
        QString::fromStdString(match->canonicalManifestLocation),
        QJsonObject{{"coordinate", coordinate},
                    {"manifestTags", manifestTags}},
        match->info.fiberInference,
    };
}

std::vector<std::string> managedManifestTags(const QJsonObject& source)
{
    std::vector<std::string> result;
    const auto values = source.value(QStringLiteral("manifestTags")).toArray();
    result.reserve(static_cast<std::size_t>(values.size()));
    for (const auto& value : values) {
        const auto tag = value.toString();
        if (!tag.isEmpty())
            result.push_back(tag.toStdString());
    }
    return result;
}

std::vector<std::string> managedCoordinateTags(
    const QJsonObject& source,
    QString* portableLocator,
    QString* error)
{
    const QJsonObject coordinate = source.value(QStringLiteral("coordinate")).toObject();
    const QString sampleId = coordinate.value(QStringLiteral("sampleId")).toString();
    const QString volumeId = coordinate.value(QStringLiteral("volumeId")).toString();
    const QString sourceLocator = coordinate.value(QStringLiteral("sourceLocator")).toString();
    const QString portable = coordinate.value(QStringLiteral("portableLocator")).toString();
    const QString coordinateSpace =
        coordinate.value(QStringLiteral("coordinateSpace")).toString();
    const int level = coordinate.value(QStringLiteral("sourceLevel")).toInt(-1);
    const qint64 factor =
        coordinate.value(QStringLiteral("coordinateScaleFactor")).toInteger(-1);
    if (sampleId.isEmpty() || volumeId.isEmpty() || sourceLocator.isEmpty() ||
        portable.isEmpty() || coordinateSpace.isEmpty() || level < 0 ||
        level > 5 || factor != (qint64{1} << level)) {
        if (error)
            *error = QStringLiteral(
                "managed run has an incomplete Open Data coordinate identity");
        return {};
    }
    if (sourceLocator.contains(QLatin1Char('#')) ||
        coordinateSpace != QStringLiteral("%1/%2@L%3")
                               .arg(sampleId, volumeId)
                               .arg(level)) {
        if (error)
            *error = QStringLiteral(
                "managed run has a non-canonical Open Data coordinate identity");
        return {};
    }
    try {
        const auto spec = vc::parseRemoteVolumeSpec(portable.toStdString());
        if (spec.baseScaleLevel != level) {
            if (error)
                *error = QStringLiteral(
                    "managed source selector level differs from its coordinate identity");
            return {};
        }
    } catch (const std::exception& exception) {
        if (error)
            *error = QString::fromUtf8(exception.what());
        return {};
    }

    std::vector<std::string> tags{
        "open-data",
        "vc-open-data-sample-id:" + sampleId.toStdString(),
        "vc-open-data-volume-id:" + volumeId.toStdString(),
        "vc-open-data-source-coordinate-level:" + std::to_string(level),
        "vc-open-data-source-coordinate-scale-factor:" +
            std::to_string(factor),
        "vc-open-data-coordinate-space:" + coordinateSpace.toStdString(),
        "vc-open-data-source-path:" + sourceLocator.toStdString(),
    };
    const auto original =
        coordinate.value(QStringLiteral("originalVoxelSizeUm"));
    const auto effective =
        coordinate.value(QStringLiteral("effectiveVoxelSizeUm"));
    if (original.isDouble() && original.toDouble() > 0.0) {
        tags.push_back(
            "vc-open-data-source-original-resolution:" +
            std::to_string(original.toDouble()));
    }
    if (effective.isDouble() && effective.toDouble() > 0.0) {
        tags.push_back(
            "vc-open-data-voxel-size-um:" +
            std::to_string(effective.toDouble()));
    }
    if (portableLocator)
        *portableLocator = portable;
    if (error)
        error->clear();
    return tags;
}

bool hasConflictingCoordinateTags(
    const std::vector<std::string>& existing,
    const std::vector<std::string>& desired)
{
    static const std::array<std::string_view, 6> prefixes{
        "vc-open-data-source-coordinate-level:",
        "vc-open-data-source-coordinate-scale-factor:",
        "vc-open-data-coordinate-space:",
        "vc-open-data-source-path:",
        "vc-open-data-source-original-resolution:",
        "vc-open-data-voxel-size-um:",
    };
    for (const auto prefix : prefixes) {
        const auto find = [prefix](const auto& values) -> const std::string* {
            const auto it = std::find_if(
                values.begin(), values.end(),
                [prefix](const std::string& value) {
                    return value.rfind(prefix, 0) == 0;
                });
            return it == values.end() ? nullptr : &*it;
        };
        const auto* oldValue = find(existing);
        const auto* newValue = find(desired);
        if (oldValue && newValue && *oldValue != *newValue)
            return true;
    }
    return false;
}

}  // namespace

QJsonObject AgentBridgeServer::handleManagerMachine(
    const QString& action,
    const QJsonValue& params,
    int timeoutMs)
{
    const int token = beginDeferred(timeoutMs + 5000, QStringLiteral("las_manager %1").arg(action));
    LasagnaManagerClient::invoke(
        this,
        action,
        params.toObject(),
        timeoutMs,
        [this, token](LasagnaManagerClient::Result result) {
            if (result.ok) {
                completeDeferredResult(token, result.data);
                return;
            }
            QJsonObject data = result.errorDetails;
            data[QStringLiteral("kind")] = result.errorKind;
            completeDeferredError(
                token,
                managerErrorCode(result),
                result.errorMessage.isEmpty()
                    ? QStringLiteral("las_manager request failed")
                    : result.errorMessage,
                data);
        });
    throw AgentBridgeDeferred{};
}

QJsonObject AgentBridgeServer::handleLasagnaAttachManifest(const QJsonValue& params)
{
    if (!_window || !_window->_state || !_window->_state->hasVpkg())
        throw AgentBridgeError{-32000, "No volume package loaded", {}};
    const QJsonObject request = params.toObject();
    QString location = request.value(QStringLiteral("location")).toString();
    if (vc::lasagna::isRemoteLasagnaLocation(location.toStdString())
        && vc::hasCredentialLikeRemoteQuery(location.toStdString())) {
        throw AgentBridgeError{
            -32602,
            "Credential-bearing manifest query parameters are not accepted",
            QJsonObject{{QStringLiteral("field"), QStringLiteral("location")}}};
    }
    const bool fiberInference =
        request.value(QStringLiteral("role")).toString() == QLatin1String("fiber_inference");
    const bool select = request.value(QStringLiteral("select")).toBool(true);
    QJsonObject managedSource;
    if (const auto* manifest = _window->cachedOpenDataManifest()) {
        if (const auto match = catalogManifestMatch(*manifest, location)) {
            if (match->fiberInference != fiberInference) {
                throw AgentBridgeError{
                    -32602,
                    "Manifest catalog role does not match the requested attachment role",
                    QJsonObject{{"location", location}}};
            }
            location = match->canonicalLocation;
            managedSource = match->managedSource;
        }
    }
    const int token = beginDeferred(120000, "Lasagna manifest attachment");
    startLasagnaAttachment(
        token, location, fiberInference, select, managedSource);
    throw AgentBridgeDeferred{};
}

void AgentBridgeServer::startLasagnaAttachment(
    int token,
    const QString& location,
    bool fiberInference,
    bool select,
    const QJsonObject& managedSource)
{
    if (!_window || !_window->_state || !_window->_state->hasVpkg()) {
        completeDeferredError(token, -32000, "No volume package loaded", {});
        return;
    }
    const auto targetPackage = _window->_state->vpkg();
    const auto cacheRoot = vc3d::remoteCacheRootForState(_window->_state);
    vc::lasagna::LasagnaDatasetOpenOptions openOptions;
    openOptions.remoteCacheRoot = cacheRoot;
    if (vc::lasagna::isRemoteLasagnaLocation(location.toStdString())) {
        auto* attachment = _window->_volumeAttachmentController.get();
        QString authError;
        if (!attachment || !attachment->resolveRemoteAuth(
                location, &openOptions.remoteAuth, &authError)) {
            QJsonObject data;
            data[QStringLiteral("detail")] = authError;
            completeDeferredError(token, -32005, "Remote authentication failed", data);
            return;
        }
    }

    std::optional<VolumeAttachmentRequest> sourceRequest;
    std::vector<std::string> coordinateTags;
    std::vector<std::string> manifestTags;
    if (!managedSource.isEmpty()) {
        QString portableLocator;
        QString identityError;
        coordinateTags = managedCoordinateTags(
            managedSource, &portableLocator, &identityError);
        manifestTags = managedManifestTags(managedSource);
        if (!identityError.isEmpty()) {
            completeDeferredError(
                token, -32009, "Managed source identity is invalid",
                QJsonObject{{QStringLiteral("detail"), identityError}});
            return;
        }
        auto* attachment = _window->_volumeAttachmentController.get();
        VolumeAttachmentRequest prepared;
        QString preparationError;
        if (!attachment || !attachment->prepare(
                portableLocator, coordinateTags,
                VolumeAttachmentPresentation::Silent, &prepared,
                &preparationError)) {
            completeDeferredError(
                token, -32005, "Managed source view could not be prepared",
                QJsonObject{{QStringLiteral("detail"), preparationError}});
            return;
        }
        if (const auto existing = targetPackage->matchingVolumeEntry(
                prepared.location.toStdString());
            existing && hasConflictingCoordinateTags(existing->tags, coordinateTags)) {
            completeDeferredError(
                token, -32009,
                "Existing source view has a different coordinate identity", {});
            return;
        }
        prepared.tags = coordinateTags;
        sourceRequest = std::move(prepared);
    }

    // A catalog open stores its validated manifest in the local exact-byte
    // cache, while a direct attachment is normally spelled as HTTPS or S3.
    // Compare the public source-manifest identity rather than the project entry
    // path so all equivalent spellings reuse that validated entry. Only take
    // this fast path when the companion source view is present too; otherwise
    // the normal transactional path must still create it.
    const std::string requestedIdentity =
        vc::canonicalRemoteObjectLocation(location.toStdString());
    const auto existingManifest = std::find_if(
        targetPackage->allLasagnaDatasetEntries().begin(),
        targetPackage->allLasagnaDatasetEntries().end(),
        [&](const vc::project::Entry& entry) {
            if (vc::project::isFiberLasagnaEntry(entry) != fiberInference)
                return false;
            return vc::canonicalRemoteObjectLocation(
                       vc3d::opendata::lasagnaSourceManifestLocation(entry)) ==
                   requestedIdentity;
        });
    const bool sourceViewPresent = !sourceRequest ||
        targetPackage->matchingVolumeEntry(
            sourceRequest->location.toStdString()).has_value();
    if (existingManifest != targetPackage->allLasagnaDatasetEntries().end() &&
        sourceViewPresent) {
        auto desiredTags = coordinateTags;
        desiredTags.insert(desiredTags.end(), manifestTags.begin(), manifestTags.end());
        const std::vector<std::string> singletonPrefixes{
            "vc-open-data-source-coordinate-level:",
            "vc-open-data-source-coordinate-scale-factor:",
            "vc-open-data-coordinate-space:",
            "vc-open-data-source-path:",
            "vc-open-data-source-original-resolution:",
            "vc-open-data-voxel-size-um:",
        };
        if (fiberInference) {
            targetPackage->reconcileFiberInferenceDatasetEntryTags(
                existingManifest->location, desiredTags, singletonPrefixes);
            if (select)
                targetPackage->setSelectedFiberInferenceDataset(
                    existingManifest->location);
        } else {
            targetPackage->reconcileLasagnaDatasetEntryTags(
                existingManifest->location, desiredTags, singletonPrefixes);
            if (select)
                targetPackage->setSelectedLasagnaDataset(existingManifest->location);
        }
        QJsonArray volumeIds;
        QString sourceVolumeId;
        if (sourceRequest) {
            try {
                const auto source = vc::project::isLocationRemote(
                        sourceRequest->location.toStdString())
                    ? Volume::NewFromUrl(
                          sourceRequest->location.toStdString(),
                          sourceRequest->remoteCacheRoot.toStdString(),
                          sourceRequest->auth,
                          vc::project::volumeMetadataFromEntryTags(
                              sourceRequest->tags))
                    : Volume::New(
                          std::filesystem::path(
                              sourceRequest->location.toStdString()));
                sourceVolumeId = QString::fromStdString(source->id());
                volumeIds.append(sourceVolumeId);
            } catch (...) {
                // The entry is already attached; failure to re-open it only
                // affects this optional diagnostic list.
            }
        }
        _window->refreshCurrentVolumePackageUi(
            select ? sourceVolumeId : QString{}, true);
        completeDeferredResult(
            token,
            QJsonObject{
                {QStringLiteral("attached"), false},
                {QStringLiteral("alreadyAttached"), true},
                {QStringLiteral("manifestLocation"), location},
                {QStringLiteral("role"), fiberInference
                     ? QStringLiteral("fiber_inference")
                     : QStringLiteral("regular")},
                {QStringLiteral("selected"), select},
                {QStringLiteral("volumeIds"), volumeIds},
                {QStringLiteral("sourceVolumeId"),
                 sourceVolumeId.isEmpty()
                     ? QJsonValue(QJsonValue::Null)
                     : QJsonValue(sourceVolumeId)},
                {QStringLiteral("warning"), QJsonValue(QJsonValue::Null)},
            });
        return;
    }

    auto* watcher = new QFutureWatcher<BridgeLasagnaAttachTaskResult>(this);
    connect(watcher, &QFutureWatcher<BridgeLasagnaAttachTaskResult>::finished,
            this,
            [this, watcher, targetPackage, location, fiberInference, select,
             cacheRoot, token, managed = !managedSource.isEmpty()]() {
        auto task = watcher->result();
        watcher->deleteLater();
        if (!task.error.isEmpty()) {
            QJsonObject data;
            data[QStringLiteral("detail")] = task.error;
            completeDeferredError(token, -32005, "Lasagna manifest attachment failed", data);
            return;
        }
        if (!_window || !_window->_state || _window->_state->vpkg() != targetPackage) {
            QJsonObject data;
            data[QStringLiteral("detail")] =
                "the open project changed while the manifest was loading";
            completeDeferredError(token, -32004, "Project changed", data);
            return;
        }
        try {
            const auto outcome = targetPackage->attachPreparedLasagnaDataset(
                location.toStdString(), task.manifestTags, fiberInference,
                task.volumes, cacheRoot, select, true,
                {"vc-open-data-source-coordinate-level:",
                 "vc-open-data-source-coordinate-scale-factor:",
                 "vc-open-data-coordinate-space:",
                 "vc-open-data-source-path:",
                 "vc-open-data-source-original-resolution:",
                 "vc-open-data-voxel-size-um:"});
            if (outcome == VolumePkg::AttachLasagnaResult::VolumeIdConflict) {
                completeDeferredError(
                    token, -32009, "A Lasagna volume conflicts with an existing volume id", {});
                return;
            }
            if (select) {
                if (fiberInference)
                    targetPackage->setSelectedFiberInferenceDataset(location.toStdString());
                else
                    targetPackage->setSelectedLasagnaDataset(location.toStdString());
            }
            const QString preferredVolume = select && !task.sourceVolumeId.empty()
                ? QString::fromStdString(task.sourceVolumeId)
                : QString{};
            _window->refreshCurrentVolumePackageUi(preferredVolume, true);
            QJsonArray volumeIds;
            for (const auto& prepared : task.volumes)
                volumeIds.append(QString::fromStdString(prepared.volume->id()));
            QJsonObject result;
            result[QStringLiteral("attached")] =
                outcome == VolumePkg::AttachLasagnaResult::Attached;
            result[QStringLiteral("alreadyAttached")] =
                outcome == VolumePkg::AttachLasagnaResult::AlreadyAttached;
            result[QStringLiteral("manifestLocation")] = location;
            result[QStringLiteral("role")] = fiberInference
                ? QStringLiteral("fiber_inference") : QStringLiteral("regular");
            result[QStringLiteral("selected")] = select;
            result[QStringLiteral("volumeIds")] = volumeIds;
            result[QStringLiteral("sourceVolumeId")] =
                task.sourceVolumeId.empty()
                    ? QJsonValue(QJsonValue::Null)
                    : QJsonValue(QString::fromStdString(task.sourceVolumeId));
            result[QStringLiteral("warning")] = managed
                ? QJsonValue(QJsonValue::Null)
                : QJsonValue(QStringLiteral(
                      "No unambiguous catalog provenance was supplied; "
                      "coordinate tags were not inferred."));
            completeDeferredResult(token, result);
        } catch (const std::exception& error) {
            QJsonObject data;
            data[QStringLiteral("detail")] = QString::fromUtf8(error.what());
            completeDeferredError(token, -32005, "Lasagna manifest attachment failed", data);
        }
    });
    watcher->setFuture(QtConcurrent::run(
        [location, openOptions, fiberInference, sourceRequest,
         coordinateTags, manifestTags]() mutable {
            BridgeLasagnaAttachTaskResult task;
            auto prepared = VolumeAttachmentController::prepareLasagnaDataset(
                location, openOptions, fiberInference);
            task.error = std::move(prepared.error);
            task.volumes = std::move(prepared.volumes);
            if (!task.error.isEmpty())
                return task;
            try {
                for (auto& output : task.volumes) {
                    for (const auto& tag : coordinateTags) {
                        if (std::find(output.tags.begin(), output.tags.end(), tag) ==
                            output.tags.end()) {
                            output.tags.push_back(tag);
                        }
                    }
                    for (const auto& tag : manifestTags) {
                        if (std::find(output.tags.begin(), output.tags.end(), tag) ==
                            output.tags.end()) {
                            output.tags.push_back(tag);
                        }
                    }
                }
                task.manifestTags = coordinateTags;
                task.manifestTags.insert(
                    task.manifestTags.end(), manifestTags.begin(), manifestTags.end());
                if (sourceRequest) {
                    const std::string sourceLocation =
                        sourceRequest->location.toStdString();
                    std::shared_ptr<Volume> sourceVolume;
                    if (vc::project::isLocationRemote(sourceLocation)) {
                        sourceVolume = Volume::NewFromUrl(
                            sourceLocation,
                            sourceRequest->remoteCacheRoot.toStdString(),
                            sourceRequest->auth,
                            vc::project::volumeMetadataFromEntryTags(
                                sourceRequest->tags));
                    } else {
                        sourceVolume = Volume::New(
                            std::filesystem::path(sourceLocation));
                    }
                    task.sourceVolumeId = sourceVolume->id();
                    task.volumes.push_back({
                        sourceLocation, sourceRequest->tags,
                        std::move(sourceVolume)});
                }
            } catch (const std::exception& error) {
                task.error = QString::fromUtf8(error.what());
            }
            return task;
        }));
}

QJsonObject AgentBridgeServer::handleManagerAttachRun(const QJsonValue& params)
{
    if (!_window || !_window->_state || !_window->_state->hasVpkg())
        throw AgentBridgeError{-32000, "No volume package loaded", {}};
    const QJsonObject request = params.toObject();
    const int token = beginDeferred(180000, "manager run attachment");
    LasagnaManagerClient::invoke(
        this,
        QStringLiteral("validate-run"),
        QJsonObject{{QStringLiteral("runId"), request.value(QStringLiteral("runId"))}},
        60000,
        [this, token, select = request.value(QStringLiteral("select")).toBool(true)](
            LasagnaManagerClient::Result result) {
            if (!result.ok) {
                QJsonObject data = result.errorDetails;
                data[QStringLiteral("kind")] = result.errorKind;
                completeDeferredError(
                    token, managerErrorCode(result), result.errorMessage, data);
                return;
            }
            const QString location =
                result.data.value(QStringLiteral("manifestLocation")).toString();
            const QString artifactKind =
                result.data.value(QStringLiteral("artifactKind")).toString();
            if (location.isEmpty()) {
                completeDeferredError(token, -32007, "Managed run has no manifest artifact", {});
                return;
            }
            startLasagnaAttachment(
                token,
                location,
                artifactKind == QLatin1String("fiber3d-prediction"),
                select,
                result.data.value(QStringLiteral("source")).toObject());
        });
    throw AgentBridgeDeferred{};
}

QJsonObject AgentBridgeServer::handleLasagnaServiceStatus(const QJsonValue&)
{
    LasagnaServiceManager& mgr = LasagnaServiceManager::instance();
    QJsonObject result;
    result["running"] = mgr.isRunning();
    result["external"] = mgr.isExternal();
    result["host"] = mgr.host();
    result["port"] = mgr.port();
    const QString err = mgr.lastError();
    result["lastError"] = err.isEmpty() ? QJsonValue() : QJsonValue(err);
    return result;
}

QJsonObject AgentBridgeServer::handleLasagnaEnsureService(const QJsonValue& params)
{
    const QJsonObject p = params.toObject();
    const bool hasHost = p.contains("host");
    const bool hasPort = p.contains("port");
    if (hasHost != hasPort) {
        QJsonObject data;
        data["detail"] = "host and port must be given together";
        throw AgentBridgeError{-32602, "host/port mismatch", data};
    }

    LasagnaServiceManager& mgr = LasagnaServiceManager::instance();

    if (hasHost && hasPort) {
        // External mode: connectToExternal pings GET /health asynchronously;
        // completion is deferred on serviceStarted/serviceError.
        const QString host = p.value("host").toString();
        const int port = p.value("port").toInt();
        const int token = beginDeferred(15000, "Lasagna external service connect");
        connect(&mgr, &LasagnaServiceManager::serviceStarted, this,
                [this, token]() {
                    LasagnaServiceManager& m = LasagnaServiceManager::instance();
                    QJsonObject result;
                    result["running"] = true;
                    result["external"] = m.isExternal();
                    result["host"] = m.host();
                    result["port"] = m.port();
                    completeDeferredResult(token, result);
                }, Qt::SingleShotConnection);
        connect(&mgr, &LasagnaServiceManager::serviceError, this,
                [this, token](const QString& message) {
                    QJsonObject data;
                    data["detail"] = message;
                    completeDeferredError(token, -32005,
                                          "Lasagna service connection failed", data);
                }, Qt::SingleShotConnection);
        mgr.connectToExternal(host, port);
        throw AgentBridgeDeferred{};
    }

    // Internal mode: ensureServiceRunning() blocks until the process is up (or
    // fails) and returns synchronously -- no deferral needed.
    const QString pythonPath = p.value("pythonPath").toString();
    if (!mgr.ensureServiceRunning(pythonPath)) {
        QJsonObject data;
        data["detail"] = mgr.lastError();
        throw AgentBridgeError{-32005, "Failed to start lasagna service", data};
    }
    QJsonObject result;
    result["running"] = true;
    result["external"] = mgr.isExternal();
    result["host"] = mgr.host();
    result["port"] = mgr.port();
    return result;
}


QJsonObject AgentBridgeServer::handleLasagnaListDatasets(const QJsonValue&)
{
    LasagnaServiceManager& mgr = LasagnaServiceManager::instance();
    if (!mgr.isRunning()) {
        QJsonObject data;
        data["detail"] = "lasagna service is not running";
        throw AgentBridgeError{-32005, "Lasagna service not running", data};
    }
    const int token = beginDeferred(10000, "Lasagna datasets fetch");
    connect(&mgr, &LasagnaServiceManager::datasetsReceived, this,
            [this, token](const QJsonArray& datasets) {
                QJsonObject result;
                result["datasets"] = datasets;
                completeDeferredResult(token, result);
            }, Qt::SingleShotConnection);
    mgr.fetchDatasets();
    throw AgentBridgeDeferred{};
}


QJsonObject AgentBridgeServer::handleLasagnaStartOptimization(const QJsonValue& params)
{
    const QJsonObject p = params.toObject();
    CState* state = _window ? _window->_state : nullptr;
    if (!state || !state->hasVpkg())
        throw AgentBridgeError{-32000, "No volume package loaded", {}};

    const QString modeStr = p.value("mode").toString();
    SegmentationLasagnaPanel::LasagnaMode mode;
    if (modeStr == QLatin1String("reoptimize"))
        mode = SegmentationLasagnaPanel::ReOptimize;
    else if (modeStr == QLatin1String("new_model"))
        mode = SegmentationLasagnaPanel::NewModel;
    else if (modeStr == QLatin1String("offset"))
        mode = SegmentationLasagnaPanel::Offset;
    else
        mode = SegmentationLasagnaPanel::Atlas;

    requireSourceIdle(QStringLiteral("lasagna"));

    SegmentationWidget* widget = _window->_segmentationWidget;
    SegmentationLasagnaPanel* panel = widget ? widget->lasagnaPanel() : nullptr;
    if (!panel) {
        QJsonObject data;
        data["detail"] = "lasagna panel is not available";
        throw AgentBridgeError{-32009, "Lasagna panel unavailable", data};
    }

    const QString configPath = p.value("configPath").toString();
    const QString atlasPath = p.value("atlasPath").toString();
    std::optional<cv::Vec3i> seed;
    if (p.contains("seed")) {
        const cv::Vec3f v = jsonToVec3(p.value("seed"), "seed");
        seed = cv::Vec3i(qRound(v[0]), qRound(v[1]), qRound(v[2]));
    }

    QString errorMessage;
    const bool started =
        panel->startOptimizationHeadless(state, mode, configPath, seed, atlasPath, &errorMessage);
    if (!started) {
        QJsonObject data;
        data["detail"] = errorMessage;
        if (errorMessage.contains(QLatin1String("config"), Qt::CaseInsensitive)) {
            data["kind"] = "config";
            throw AgentBridgeError{-32007, "Lasagna config not found", data};
        }
        if (errorMessage.contains(QLatin1String("atlas"), Qt::CaseInsensitive)) {
            data["kind"] = "atlas";
            throw AgentBridgeError{-32007, "No atlas selected", data};
        }
        throw AgentBridgeError{-32005, "Lasagna optimization failed to start", data};
    }

    // The optimizationStarted/jobStarted signals may already have fired
    // synchronously (direct connection, same thread) and registered this as
    // an external job via handleLasagnaStarted/handleLasagnaJobStarted --
    // reuse that record rather than double-registering.
    QString jobId;
    auto it = _activeJobs.find(QStringLiteral("lasagna"));
    if (it != _activeJobs.end()) {
        it.value().kind = QStringLiteral("lasagna.optimize");
        jobId = it.value().id;
    } else {
        jobId = beginJob(QStringLiteral("lasagna"), QStringLiteral("lasagna.optimize"),
                          QStringLiteral("Lasagna optimization started"),
                          /*broadcastStart=*/true);
    }

    QJsonObject result;
    result["jobId"] = jobId;
    result["kind"] = "lasagna.optimize";
    result["source"] = "lasagna";
    return result;
}


QJsonObject AgentBridgeServer::handleLasagnaJobs(const QJsonValue&)
{
    LasagnaServiceManager& mgr = LasagnaServiceManager::instance();
    if (!mgr.isRunning()) {
        QJsonObject data;
        data["detail"] = "lasagna service is not running";
        throw AgentBridgeError{-32005, "Lasagna service not running", data};
    }
    const int token = beginDeferred(10000, "Lasagna jobs fetch");
    connect(&mgr, &LasagnaServiceManager::jobsUpdated, this,
            [this, token](const QJsonArray& jobs) {
                QJsonObject result;
                result["jobs"] = jobs;
                completeDeferredResult(token, result);
            }, Qt::SingleShotConnection);
    mgr.fetchJobs();
    throw AgentBridgeDeferred{};
}


QJsonObject AgentBridgeServer::handleLasagnaCancel(const QJsonValue& params)
{
    const QJsonObject p = params.toObject();
    LasagnaServiceManager& mgr = LasagnaServiceManager::instance();

    QString serviceJobId;
    if (!p.contains("jobId")) {
        if (!jobIsRunning(QStringLiteral("lasagna"))) {
            QJsonObject data;
            data["kind"] = "job";
            throw AgentBridgeError{-32007, "No active lasagna job", data};
        }
        if (!mgr.isRunning()) {
            QJsonObject data;
            data["detail"] = "lasagna service is not running";
            throw AgentBridgeError{-32005, "Lasagna service not running", data};
        }
        mgr.stopOptimization();
    } else {
        const QString jobId = p.value("jobId").toString();
        if (jobId.startsWith(QLatin1String("job-"))) {
            const JobRecord* job = jobById(jobId);
            if (!job) {
                QJsonObject data;
                data["kind"] = "job";
                data["id"] = jobId;
                throw AgentBridgeError{-32007, QStringLiteral("Unknown job id: %1").arg(jobId),
                                       data};
            }
            serviceJobId = job->externalId;
        } else {
            serviceJobId = jobId;  // raw service job id passthrough.
        }
        if (!mgr.isRunning()) {
            QJsonObject data;
            data["detail"] = "lasagna service is not running";
            throw AgentBridgeError{-32005, "Lasagna service not running", data};
        }
        mgr.cancelJob(serviceJobId);
    }

    QJsonObject result;
    result["cancelRequested"] = true;
    result["serviceJobId"] = serviceJobId.isEmpty() ? QJsonValue() : QJsonValue(serviceJobId);
    return result;
}


QJsonObject AgentBridgeServer::handleLasagnaSelectOutputSegment(const QJsonValue& params)
{
    const QJsonObject p = params.toObject();
    const QString name = p.value("name").toString();
    if (name.isEmpty()) {
        QJsonObject data;
        data["param"] = "name";
        throw AgentBridgeError{-32602, "name is required", data};
    }
    CState* state = _window ? _window->_state : nullptr;
    if (!state || !state->hasVpkg())
        throw AgentBridgeError{-32000, "No volume package loaded", {}};

    SurfacePanelController* panel = _window->_surfacePanel.get();
    if (!panel || !panel->selectSurfaceById(name.toStdString())) {
        QJsonObject data;
        data["kind"] = "segment";
        data["id"] = name;
        throw AgentBridgeError{-32007,
                               QStringLiteral("Unknown or unselectable segment: %1").arg(name),
                               data};
    }

    QJsonObject result;
    result["selected"] = true;
    result["name"] = name;
    return result;
}


QJsonObject AgentBridgeServer::handleLasagnaRepeatLast(const QJsonValue&)
{
    CState* state = _window ? _window->_state : nullptr;
    if (!state || !state->hasVpkg())
        throw AgentBridgeError{-32000, "No volume package loaded", {}};

    requireSourceIdle(QStringLiteral("lasagna"));

    SegmentationWidget* widget = _window->_segmentationWidget;
    SegmentationLasagnaPanel* panel = widget ? widget->lasagnaPanel() : nullptr;
    if (!panel) {
        QJsonObject data;
        data["detail"] = "lasagna panel is not available";
        throw AgentBridgeError{-32009, "Lasagna panel unavailable", data};
    }

    // repeatLastLasagnaAction() re-emits lasagnaOptimizeRequested, which
    // CWindow routes to the *interactive* startOptimization(state,
    // statusBar()) overload -- unsafe here. Use the headless
    // twin, which calls startOptimizationHeadless directly instead.
    QString errorMessage;
    const bool started = panel->repeatLastLasagnaActionHeadless(state, &errorMessage);
    if (!started) {
        QJsonObject data;
        data["detail"] = errorMessage;
        throw AgentBridgeError{-32005, "Nothing to repeat", data};
    }

    // Same synchronous-registration caveat as handleLasagnaStartOptimization.
    QString jobId;
    auto it = _activeJobs.find(QStringLiteral("lasagna"));
    if (it != _activeJobs.end()) {
        it.value().kind = QStringLiteral("lasagna.optimize");
        jobId = it.value().id;
    } else {
        jobId = beginJob(QStringLiteral("lasagna"), QStringLiteral("lasagna.optimize"),
                          QStringLiteral("Lasagna optimization started"),
                          /*broadcastStart=*/true);
    }

    QJsonObject result;
    result["jobId"] = jobId;
    result["kind"] = "lasagna.optimize";
    result["source"] = "lasagna";
    return result;
}


QJsonObject AgentBridgeServer::handleWorkspaceSwitch(const QJsonValue& params)
{
    const QJsonObject p = params.toObject();
    const QString name = p.value("name").toString();

    CState* state = _window ? _window->_state : nullptr;
    if (!state || !state->hasVpkg())
        throw AgentBridgeError{-32000, "No volume package loaded", {}};

    if (name == QLatin1String("main")) {
        _window->switchToMainWorkspace();
    } else if (name == QLatin1String("lasagna")) {
        _window->switchToLasagnaWorkspace();
    } else if (name == QLatin1String("spiral")) {
        _window->switchToSpiralWorkspace();
    } else {
        _window->switchToFiberSliceWorkspace();
    }

    QJsonObject result;
    result["workspace"] = name;
    return result;
}
