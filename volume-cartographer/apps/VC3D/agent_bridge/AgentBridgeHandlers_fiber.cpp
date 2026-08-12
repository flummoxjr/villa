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
#include <QStatusBar>
#include <QTabWidget>
#include <QTimer>
#include <QVector3D>
#include <QWidget>
#include <QtConcurrent>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <unordered_set>

#include "CWindow.hpp"
#include "AxisAlignedSliceController.hpp"
#include "CState.hpp"
#include "LasagnaServiceManager.hpp"
#include "LineAnnotationController.hpp"
#include "LineAnnotationDialog.hpp"
#include "MenuActionController.hpp"
#include "OpenDataCoordinateIdentity.hpp"
#include "OpenDataLasagna.hpp"
#include "OpenDataManifest.hpp"
#include "OpenDataSampleProject.hpp"
#include "OpenDataSegmentCache.hpp"
#include "RemoteVolumeCachePaths.hpp"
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
#include "vc/fiber_tracer/FiberTraceMetric.hpp"
#include "vc/lasagna/Dataset.hpp"
#include "vc/ui/VCCollection.hpp"


// ---------------------------------------------------------------------------
// Line-annotation / fiber RPCs
// ---------------------------------------------------------------------------

namespace {

template <typename Operation>
QString captureFiberError(LineAnnotationController* controller, Operation&& operation)
{
    const bool wasSuppressed = controller->errorDialogsSuppressed();
    controller->setErrorDialogsSuppressed(true);
    (void)controller->takeLastSuppressedError();
    try {
        operation();
    } catch (...) {
        controller->setErrorDialogsSuppressed(wasSuppressed);
        throw;
    }
    const QString error = controller->takeLastSuppressedError();
    controller->setErrorDialogsSuppressed(wasSuppressed);
    return error;
}

// Parses a fiber id param: a decimal string (the canonical wire form because
// uint64 ids serialize as strings) or a non-negative integer number.
uint64_t jsonToFiberId(const QJsonValue& value, const char* paramName)
{
    QJsonObject data;
    data["param"] = QString::fromLatin1(paramName);
    if (value.isString()) {
        bool ok = false;
        const uint64_t id = value.toString().toULongLong(&ok);
        if (ok && id != 0)
            return id;
        data["value"] = value.toString();
        throw AgentBridgeError{-32602,
            QStringLiteral("%1 must be a positive decimal fiber id")
                .arg(QLatin1String(paramName)), data};
    }
    if (value.isDouble()) {
        const double d = value.toDouble();
        // Reject a finite double that would overflow uint64 on cast (e.g. 1e300):
        // 2^64 is exactly representable as double, so require strictly below it.
        if (std::isfinite(d) && d > 0 && std::floor(d) == d && d < std::ldexp(1.0, 64))
            return static_cast<uint64_t>(d);
        data["value"] = value;
        throw AgentBridgeError{-32602,
            QStringLiteral("%1 must be a positive integer fiber id")
                .arg(QLatin1String(paramName)), data};
    }
    throw AgentBridgeError{-32602,
        QStringLiteral("%1 is required (fiber id as a string)")
            .arg(QLatin1String(paramName)), data};
}

std::string resolveProjectLocation(const std::string& location,
                                   const VolumePkg& pkg)
{
    if (location.empty() || vc::project::isLocationRemote(location))
        return location;
    return vc::project::resolveLocalPath(
        location, pkg.path().parent_path()).string();
}

struct ManifestCoordinateLookup {
    std::optional<vc3d::opendata::CoordinateIdentity> coordinate;
    bool ambiguous = false;
    bool matchedOpenDataEntry = false;
};

ManifestCoordinateLookup coordinateForManifestLocation(
    const vc3d::opendata::OpenDataManifest* manifest,
    const std::vector<vc::project::Entry>& entries,
    const std::string& location,
    const std::filesystem::path& projectDirectory = {})
{
    ManifestCoordinateLookup result;
    const auto addCoordinate = [&result](
        std::optional<vc3d::opendata::CoordinateIdentity> candidate) {
        if (!candidate)
            return;
        if (candidate->sourcePath.empty() ||
            !std::isfinite(candidate->sourceOriginalResolution) ||
            !(candidate->sourceOriginalResolution > 0.0)) {
            return;
        }
        const double resolutionTolerance = 1.0e-9 * std::max({
            1.0,
            std::abs(candidate->sourceOriginalResolution),
            result.coordinate
                ? std::abs(result.coordinate->sourceOriginalResolution)
                : 0.0,
        });
        if (result.coordinate &&
            (result.coordinate->coordinateSpace != candidate->coordinateSpace ||
             !vc::core::util::openDataCoordinatesShareBase(
                 *result.coordinate, *candidate) ||
             std::abs(result.coordinate->sourceOriginalResolution -
                      candidate->sourceOriginalResolution) >
                 resolutionTolerance)) {
            result.ambiguous = true;
            return;
        }
        result.coordinate = candidate;
    };

    for (const auto& entry : entries) {
        if (vc3d::opendata::lasagnaEntryMatchesManifestLocation(
                entry, location, projectDirectory)) {
            if (vc::project::hasEntryTag(
                    entry, vc3d::opendata::kOpenDataLasagnaEntryTag)) {
                result.matchedOpenDataEntry = true;
            }
            addCoordinate(
                vc3d::opendata::coordinateIdentityFromTags(entry.tags));
        }
    }
    if (!manifest)
        return result;
    const auto matches = vc3d::opendata::findOpenDataLasagnaManifestMatches(
        *manifest, location);
    if (matches.size() > 1) {
        result.ambiguous = true;
        return result;
    }
    if (matches.empty())
        return result;
    addCoordinate(
        vc3d::opendata::coordinateIdentityForOpenDataLasagnaManifestMatch(
            matches.front()));
    return result;
}

QJsonValue finiteJson(double value)
{
    return std::isfinite(value) ? QJsonValue(value)
                                : QJsonValue(QJsonValue::Null);
}

QJsonObject fiberMetricResultJson(
    const vc::fiber_tracer::FiberTraceMetricResult& output)
{
    const auto& metric = output.metric;
    QJsonArray segments;
    for (const auto& segment : metric.segments) {
        segments.append(QJsonObject{
            {"startControlPointIndex", static_cast<qint64>(segment.startControlPointIndex)},
            {"targetControlPointIndex", static_cast<qint64>(segment.targetControlPointIndex)},
            {"success", segment.success},
            {"restart", segment.restart},
            {"reason", QString::fromStdString(segment.reason)},
            {"inPlaneErrorTraceVoxels", finiteJson(segment.inPlaneErrorTraceVoxels)},
            {"inPlaneErrorBaseVoxels", finiteJson(segment.inPlaneErrorBaseVoxels)},
            {"referenceArcDistanceVoxels", finiteJson(segment.referenceArcDistanceVoxels)},
            {"tracePointCount", static_cast<qint64>(segment.trace.points.size())},
        });
    }

    QJsonObject result{
        {"restartCount", metric.restartCount},
        {"lookaheadRetryCount", metric.lookaheadRetryCount},
        {"lookaheadRetryRecoveredCount", metric.lookaheadRetryRecoveredCount},
        {"segmentCount", metric.segmentCount},
        {"restartsPerKvx", finiteJson(metric.restartsPerKvx)},
        {"referenceLengthVoxels", finiteJson(metric.referenceLengthVoxels)},
        {"stitchedTracePointCount", static_cast<qint64>(metric.stitchedTrace.size())},
        {"segments", segments},
    };
    result["referenceLengthMeters"] = metric.referenceLengthMeters
        ? finiteJson(*metric.referenceLengthMeters) : QJsonValue(QJsonValue::Null);
    result["restartsPerMeter"] = metric.restartsPerMeter
        ? finiteJson(*metric.restartsPerMeter) : QJsonValue(QJsonValue::Null);

    const auto& profile = output.profile;
    QJsonObject profileJson{
        {"oneWayCalls", static_cast<qint64>(profile.oneWayCalls)},
        {"generations", static_cast<qint64>(profile.generations)},
        {"candidateTasks", static_cast<qint64>(profile.candidateTasks)},
        {"lookaheadFinalFrontiers", static_cast<qint64>(profile.lookaheadFinalFrontiers)},
        {"lookaheadTotalParents", static_cast<qint64>(profile.lookaheadTotalParents)},
        {"lookaheadRequiredParents", static_cast<qint64>(profile.lookaheadRequiredParents)},
        {"lookaheadEvaluatedParents", static_cast<qint64>(profile.lookaheadEvaluatedParents)},
        {"predictionBatchSeconds", profile.predictionBatchSeconds},
        {"predictionDecodeSeconds", profile.predictionDecodeSeconds},
        {"normalBatchSeconds", profile.normalBatchSeconds},
        {"normalDecodeSeconds", profile.normalDecodeSeconds},
        {"candidateScoreSeconds", profile.candidateScoreSeconds},
        {"frontierSeconds", profile.frontierSeconds},
        {"pruneSeconds", profile.pruneSeconds},
    };

    return QJsonObject{
        {"metric", result},
        {"synthesizedEndpointAnchors", output.synthesizedEndpointAnchors},
        {"scales", QJsonObject{
            {"traceToBaseScale", output.scales.traceToBaseScale},
            {"predictionToBaseScale", output.scales.predictionToBaseScale},
            {"predictionSpacingInTraceVoxels", output.scales.predictionSpacingInTraceVoxels},
        }},
        {"timing", QJsonObject{
            {"wallSeconds", output.wallSeconds},
            {"cpuSeconds", output.cpuSeconds},
        }},
        {"profile", profileJson},
    };
}
} // namespace


// Shared preamble: requires an open volume package and a live controller.
LineAnnotationController* AgentBridgeServer::fiberController() const
{
    CState* state = _window ? _window->_state : nullptr;
    if (!state || !state->hasVpkg())
        throw AgentBridgeError{-32000, "No volume package loaded", {}};
    LineAnnotationController* ctrl =
        _window->_lineAnnotationController ? _window->_lineAnnotationController.get() : nullptr;
    if (!ctrl)
        throw AgentBridgeError{-32010, "Line annotation controller unavailable", {}};
    return ctrl;
}


// Throws -32007 kind:"fiber" unless `fiberId` is a currently-loaded fiber.
void AgentBridgeServer::requireKnownFiber(LineAnnotationController* ctrl, quint64 fiberId) const
{
    for (const auto& summary : ctrl->fiberSummaries()) {
        if (summary.id == fiberId)
            return;
    }
    QJsonObject data;
    data["kind"] = "fiber";
    data["id"] = QString::number(fiberId);
    throw AgentBridgeError{-32007, "Unknown fiber id", data};
}


QJsonObject AgentBridgeServer::handleFiberLaunch(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();

    VolumeViewerBase* viewer = resolveViewer(p.value("viewer"));
    auto* chunked = dynamic_cast<CChunkedVolumeViewer*>(viewer);
    if (!chunked) {
        QJsonObject data;
        data["detail"] = "viewer is not a chunked volume viewer";
        throw AgentBridgeError{-32009, "Unsupported viewer for fiber.launch", data};
    }
    if (!chunked->currentVolume())
        throw AgentBridgeError{-32001, "No volume loaded", {}};

    // Use the same position round-trip rule as canvas.click.
    const QString space =
        p.value("space").toString(QStringLiteral("volume"));
    QPointF scenePos;
    if (space == QLatin1String("scene")) {
        const QJsonObject po = p.value("position").toObject();
        scenePos = QPointF(jsonRequireFiniteFloat(po.value("x"), "x"),
                           jsonRequireFiniteFloat(po.value("y"), "y"));
    } else {
        const cv::Vec3f vol = jsonToVec3(p.value("position"), "position");
        scenePos = chunked->volumeToScene(vol);
        const cv::Vec3f back = chunked->sceneToVolume(scenePos);
        const double dist = cv::norm(back - vol);
        if (!std::isfinite(dist) || dist > 2.0) {
            QJsonObject data;
            data["point"] = vec3ToJson(vol);
            data["detail"] = QStringLiteral(
                "point is not on this viewer's view (round-trip %1 voxels)")
                    .arg(dist, 0, 'f', 3);
            throw AgentBridgeError{-32003, "Invalid coordinates", data};
        }
    }

    if (!ctrl->canLaunchFromViewer(chunked)) {
        QJsonObject data;
        data["detail"] = "this viewer's surface does not support launching the "
                         "line-annotation workspace";
        throw AgentBridgeError{-32009, "Cannot launch line annotation from this viewer", data};
    }
    if (!chunked->sampleSceneVolume(scenePos)) {
        QJsonObject data;
        data["detail"] = "the position does not sample a volume point on this viewer";
        throw AgentBridgeError{-32003, "Invalid coordinates", data};
    }

    const bool replaceOwning = p.value("replaceOwning").toBool(true);
    const QString err = captureFiberError(ctrl, [&] {
        ctrl->launchFromViewerAtPoint(chunked, scenePos, replaceOwning);
    });
    if (!err.isEmpty()) {
        QJsonObject data;
        data["detail"] = err;
        throw AgentBridgeError{-32005, "fiber.launch failed", data};
    }

    QJsonObject result;
    result["launched"] = true;
    return result;
}


QJsonObject AgentBridgeServer::handleFiberList(const QJsonValue&)
{
    LineAnnotationController* ctrl = fiberController();

    QJsonArray fibers;
    for (const auto& s : ctrl->fiberSummaries()) {
        QJsonObject f;
        f["fiberId"] = QString::number(s.id);
        f["name"] = QString::fromStdString(s.name);
        f["controlPointCount"] = s.controlPointCount;
        f["linePointCount"] = s.linePointCount;
        f["lengthVx"] = s.lengthVx;
        f["automaticHvTag"] = QString::fromStdString(s.automaticHvTag);
        f["manualHvTag"] = QString::fromStdString(s.manualHvTag);
        f["automaticCertainty"] = s.automaticCertainty;
        switch (s.traceState) {
        case vc3d::line_annotation::FiberTraceState::Predictions:
            f["traceState"] = "predictions";
            break;
        case vc3d::line_annotation::FiberTraceState::Mixed:
            f["traceState"] = "mixed";
            break;
        case vc3d::line_annotation::FiberTraceState::Legacy:
            f["traceState"] = "legacy";
            break;
        }
        f["traceNeedsReview"] = s.traceNeedsReview;
        f["traceVerified"] = s.traceVerified;
        QJsonArray tags;
        for (const auto& tag : s.tags)
            tags.push_back(QString::fromStdString(tag));
        f["tags"] = tags;
        QJsonArray spans;
        for (const auto& sp : s.spans) {
            QJsonObject span;
            span["spanIndex"] = sp.spanIndex;
            span["firstControlIndex"] = sp.firstControlIndex;
            span["secondControlIndex"] = sp.secondControlIndex;
            span["controlPointCount"] = sp.controlPointCount;
            span["linePointCount"] = sp.linePointCount;
            span["lengthVx"] = sp.lengthVx;
            span["interpMode"] = QString(QChar::fromLatin1(sp.interpMarker));
            if (!sp.fiberManifest.empty()) {
                span["fiberManifest"] = QString::fromStdString(sp.fiberManifest);
            }
            spans.push_back(span);
        }
        f["spans"] = spans;
        fibers.push_back(f);
    }

    QJsonArray knownTags;
    for (const auto& tag : ctrl->knownFiberTags())
        knownTags.push_back(QString::fromStdString(tag));

    QJsonObject result;
    result["fibers"] = fibers;
    result["knownTags"] = knownTags;
    return result;
}


QJsonObject AgentBridgeServer::handleFiberOpen(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();

    const uint64_t fiberId = jsonToFiberId(p.value("fiberId"), "fiberId");
    requireKnownFiber(ctrl, fiberId);

    // At most one selector.
    int selectors = 0;
    if (p.contains("controlPointIndex")) ++selectors;
    if (p.contains("linePointIndex")) ++selectors;
    if (p.contains("span")) ++selectors;
    if (selectors > 1) {
        QJsonObject data;
        data["detail"] = "pass at most one of controlPointIndex, linePointIndex, span";
        throw AgentBridgeError{-32602, "Conflicting fiber.open selectors", data};
    }

    const QString err = captureFiberError(ctrl, [&] {
        if (p.contains("controlPointIndex")) {
            ctrl->openFiberAtControlPoint(
                fiberId, p.value("controlPointIndex").toInt());
        } else if (p.contains("linePointIndex")) {
            ctrl->openFiberAtLinePointIndex(
                fiberId, p.value("linePointIndex").toInt());
        } else if (p.contains("span")) {
            const QJsonValue sv = p.value("span");
            if (sv.toArray().size() != 2) {
                QJsonObject data;
                data["param"] = "span";
                throw AgentBridgeError{
                    -32602, "span must be [firstControlIndex, secondControlIndex]", data};
            }
            const QJsonArray sa = sv.toArray();
            ctrl->openFiberSpan(fiberId,
                                sa.at(0).toInt(),
                                sa.at(1).toInt());
        } else {
            ctrl->openFiber(fiberId);
        }
    });
    if (!err.isEmpty()) {
        QJsonObject data;
        data["detail"] = err;
        throw AgentBridgeError{-32005, "fiber.open failed", data};
    }

    QJsonObject result;
    result["opened"] = true;
    result["fiberId"] = QString::number(fiberId);
    return result;
}


QJsonObject AgentBridgeServer::handleFiberSetFollow(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();
    const bool enabled = p.value("enabled").toBool();

    LineAnnotationDialog* dialog = ctrl->mostRecentLineAnnotationDialog();
    if (!dialog) {
        QJsonObject data;
        data["kind"] = "fiber_workspace";
        data["detail"] = "no line-annotation workspace is open";
        throw AgentBridgeError{-32007, "No line-annotation workspace open", data};
    }

    dialog->setCutFollowEnabled(enabled);

    QJsonObject result;
    result["enabled"] = dialog->cutFollowEnabled();
    return result;
}


QJsonObject AgentBridgeServer::handleFiberSave(const QJsonValue&)
{
    LineAnnotationController* ctrl = fiberController();
    const int token = beginDeferred(120000, "fiber saves");
    QPointer<AgentBridgeServer> self(this);
    ctrl->saveOpenFibersHeadless(
        [self, token](bool success, const QString& error) {
            if (!self) {
                return;
            }
            if (success) {
                QJsonObject result;
                result["saved"] = true;
                self->completeDeferredResult(token, result);
                return;
            }
            QJsonObject data;
            data["detail"] = error;
            self->completeDeferredError(token, -32005, "fiber.save failed", data);
        });
    throw AgentBridgeDeferred{};
}


QJsonObject AgentBridgeServer::handleFiberDelete(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();

    const QJsonValue idsv = p.value("fiberIds");
    if (idsv.toArray().isEmpty()) {
        QJsonObject data;
        data["param"] = "fiberIds";
        throw AgentBridgeError{-32602, "fiberIds must be a non-empty array of fiber ids", data};
    }

    std::vector<uint64_t> ids;
    for (const QJsonValue& v : idsv.toArray())
        ids.push_back(jsonToFiberId(v, "fiberIds"));

    // All-or-nothing validation: any unknown id fails the call.
    for (uint64_t id : ids)
        requireKnownFiber(ctrl, id);

    const QString err = captureFiberError(ctrl, [&] { ctrl->deleteFibers(ids); });

    // Determine what actually got removed (deleteFibers continues past
    // per-file failures).
    std::unordered_set<uint64_t> remaining;
    for (const auto& s : ctrl->fiberSummaries())
        remaining.insert(s.id);
    QJsonArray deleted;
    bool allDeleted = true;
    for (uint64_t id : ids) {
        if (remaining.count(id)) {
            allDeleted = false;
        } else {
            deleted.push_back(QString::number(id));
        }
    }
    if (!allDeleted) {
        QJsonObject data;
        data["detail"] = err.isEmpty()
            ? QStringLiteral("some fibers could not be deleted") : err;
        data["deleted"] = deleted;
        throw AgentBridgeError{-32005, "fiber.delete partially failed", data};
    }

    QJsonObject result;
    result["deleted"] = deleted;
    return result;
}


QJsonObject AgentBridgeServer::handleFiberSetTag(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();

    const uint64_t fiberId = jsonToFiberId(p.value("fiberId"), "fiberId");
    const QString tag = p.value("tag").toString().trimmed();
    if (tag.isEmpty()) {
        QJsonObject data;
        data["param"] = "tag";
        throw AgentBridgeError{-32602, "tag must be a non-empty string", data};
    }
    const bool enabled = p.value("enabled").toBool();

    requireKnownFiber(ctrl, fiberId);

    const QString err = captureFiberError(
        ctrl, [&] { ctrl->setFiberTag(fiberId, tag, enabled); });
    if (!err.isEmpty()) {
        QJsonObject data;
        data["detail"] = err;
        throw AgentBridgeError{-32005, "fiber.set_tag failed", data};
    }

    QJsonObject result;
    result["fiberId"] = QString::number(fiberId);
    result["tag"] = tag;
    result["enabled"] = enabled;
    return result;
}


QJsonObject AgentBridgeServer::handleFiberCreateAtlas(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();

    const uint64_t fiberId = jsonToFiberId(p.value("fiberId"), "fiberId");
    requireKnownFiber(ctrl, fiberId);

    // createAtlasFromFiber is synchronous, but its error and rebuild dialogs are
    // unsafe for remote calls. Run the dialog-free split and display the result
    // through displayAtlasFromDirectoryHeadless.
    QString err;
    std::filesystem::path atlasDir;
    if (!ctrl->createAtlasFromFiberHeadless(fiberId, &err, &atlasDir)) {
        QJsonObject data;
        data["detail"] = err;
        throw AgentBridgeError{-32005, "Atlas creation failed", data};
    }

    QString displayErr;
    const bool displayed = _window->displayAtlasFromDirectoryHeadless(atlasDir, &displayErr);

    QJsonObject result;
    result["atlasDir"] = QString::fromStdString(atlasDir.string());
    result["displayed"] = displayed;
    if (!displayed && !displayErr.isEmpty())
        result["displayDetail"] = displayErr;
    return result;
}


QJsonObject AgentBridgeServer::handleFiberExport(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();

    const QString pathStr = p.value("path").toString();
    if (pathStr.isEmpty()) {
        QJsonObject data;
        data["param"] = "path";
        throw AgentBridgeError{-32602, "path is required", data};
    }
    const double scale = p.value("scale").toDouble(1.0);

    QString err;
    int exported = 0;
    if (!ctrl->exportFibersToPath(std::filesystem::path(pathStr.toStdString()),
                                  scale, &err, &exported)) {
        QJsonObject data;
        data["detail"] = err;
        throw AgentBridgeError{-32005, "fiber.export failed", data};
    }

    QJsonObject result;
    result["exported"] = exported;
    result["path"] = pathStr;
    return result;
}


QJsonObject AgentBridgeServer::handleFiberImport(const QJsonValue& params)
{
    LineAnnotationController* ctrl = fiberController();
    const QJsonObject p = params.toObject();

    const QString pathStr = p.value("path").toString();
    if (pathStr.isEmpty()) {
        QJsonObject data;
        data["param"] = "path";
        throw AgentBridgeError{-32602, "path is required", data};
    }
    const double scale = p.value("scale").toDouble(1.0);

    const std::filesystem::path importPath(pathStr.toStdString());
    std::error_code ec;
    if (!std::filesystem::exists(importPath, ec)) {
        QJsonObject data;
        data["kind"] = "path";
        data["path"] = pathStr;
        throw AgentBridgeError{-32007, "Import path does not exist", data};
    }

    QString err;
    int imported = 0;
    int skipped = 0;
    if (!ctrl->importFibersFromPath(importPath, scale, &err, &imported, &skipped)) {
        QJsonObject data;
        data["detail"] = err;
        data["skipped"] = skipped;
        throw AgentBridgeError{-32005, "fiber.import failed", data};
    }

    QJsonObject result;
    result["imported"] = imported;
    result["skipped"] = skipped;
    return result;
}


QJsonObject AgentBridgeServer::handleFiberTraceMetric(const QJsonValue& params)
{
    const QJsonObject p = params.toObject();
    const bool hasFiberId = p.contains("fiberId") && !p.value("fiberId").isNull();
    const QString explicitFiberLocation = p.value("fiberLocation").toString();
    const bool hasFiberLocation = !explicitFiberLocation.isEmpty();
    if (hasFiberId == hasFiberLocation) {
        QJsonObject data;
        data["params"] = QJsonArray{"fiberId", "fiberLocation"};
        throw AgentBridgeError{
            -32602, "exactly one of fiberId or fiberLocation is required", data};
    }

    requireSourceIdle(QStringLiteral("fiber_metric"));
    CState* state = _window ? _window->_state : nullptr;
    const auto pkg = state ? state->vpkg() : nullptr;

    vc::fiber_tracer::FiberTraceMetricRequest request;
    if (hasFiberId) {
        LineAnnotationController* ctrl = fiberController();
        const uint64_t id = jsonToFiberId(p.value("fiberId"), "fiberId");
        requireKnownFiber(ctrl, id);
        request.fiberJsonPath = ctrl->fiberFilePath(id);
        if (request.fiberJsonPath.empty()) {
            QJsonObject data;
            data["kind"] = "fiber";
            data["id"] = QString::number(id);
            throw AgentBridgeError{
                -32007, "Fiber must be saved before running the metric", data};
        }
    } else {
        request.fiberLocation = explicitFiberLocation.toStdString();
    }

    const QString fiberManifestParam = p.value("fiberManifestLocation").toString();
    const QString normalManifestParam = p.value("normalManifestLocation").toString();
    if (!fiberManifestParam.isEmpty()) {
        request.fiberManifestLocation = fiberManifestParam.toStdString();
    } else if (pkg && !pkg->selectedFiberInferenceDataset().empty()) {
        request.fiberManifestLocation = resolveProjectLocation(
            pkg->selectedFiberInferenceDataset(), *pkg);
    }
    if (!normalManifestParam.isEmpty()) {
        request.normalManifestLocation = normalManifestParam.toStdString();
    } else if (pkg && !pkg->selectedLasagnaDataset().empty()) {
        request.normalManifestLocation = resolveProjectLocation(
            pkg->selectedLasagnaDataset(), *pkg);
    }
    if (request.fiberManifestLocation.empty() || request.normalManifestLocation.empty()) {
        QJsonObject data;
        data["fiberManifestLocationMissing"] = request.fiberManifestLocation.empty();
        data["normalManifestLocationMissing"] = request.normalManifestLocation.empty();
        throw AgentBridgeError{
            -32007,
            "Prediction and normal manifests are required explicitly or as selected project datasets",
            data};
    }
    const auto rejectCredentialQuery = [](const char* field,
                                          const std::string& location) {
        if (vc::lasagna::isRemoteLasagnaLocation(location)
            && vc::hasCredentialLikeRemoteQuery(location)) {
            throw AgentBridgeError{
                -32602,
                "Credential-bearing remote query parameters are not accepted",
                QJsonObject{{"field", QString::fromLatin1(field)}}};
        }
    };
    rejectCredentialQuery("fiberLocation", request.fiberLocation);
    rejectCredentialQuery(
        "fiberManifestLocation", request.fiberManifestLocation);
    rejectCredentialQuery(
        "normalManifestLocation", request.normalManifestLocation);

    const QString cacheParam = p.value("remoteCacheDir").toString();
    if (!cacheParam.isEmpty()) {
        request.remoteCacheDir = cacheParam.toStdString();
    } else if (state && pkg) {
        request.remoteCacheDir = vc3d::remoteCacheRootForState(state);
    }
    const bool usesRemote =
        vc::lasagna::isRemoteLasagnaLocation(request.fiberManifestLocation) ||
        vc::lasagna::isRemoteLasagnaLocation(request.normalManifestLocation) ||
        (!request.fiberLocation.empty() &&
         vc::lasagna::isRemoteLasagnaLocation(request.fiberLocation));
    if (usesRemote && request.remoteCacheDir.empty()) {
        QJsonObject data;
        data["param"] = "remoteCacheDir";
        throw AgentBridgeError{
            -32602, "remoteCacheDir is required for explicit remote mode without a project", data};
    }
    const bool hasExplicitManifest =
        !fiberManifestParam.isEmpty() || !normalManifestParam.isEmpty();
    request.requireCoordinateIdentity = usesRemote || hasExplicitManifest;
    request.requireFiberCoordinateIdentity =
        !request.fiberLocation.empty() &&
        vc::lasagna::isRemoteLasagnaLocation(request.fiberLocation);

    // Catalog matching is useful even in explicit mode without an active
    // project. Ambiguity is rejected synchronously, before the metric worker
    // can materialize any Zarr metadata or chunks. A unique catalog miss may
    // still be proven by provenance embedded in both manifests.
    const auto* catalogManifest = _window
        ? _window->cachedOpenDataManifest() : nullptr;
    const auto fiberEntries = pkg
        ? pkg->fiberInferenceDatasetEntries()
        : std::vector<vc::project::Entry>{};
    const auto normalEntries = pkg
        ? pkg->lasagnaDatasetEntries()
        : std::vector<vc::project::Entry>{};
    const auto fiberLookup = coordinateForManifestLocation(
        catalogManifest, fiberEntries, request.fiberManifestLocation,
        pkg ? pkg->path().parent_path() : std::filesystem::path{});
    const auto normalLookup = coordinateForManifestLocation(
        catalogManifest, normalEntries, request.normalManifestLocation,
        pkg ? pkg->path().parent_path() : std::filesystem::path{});
    if (fiberLookup.ambiguous || normalLookup.ambiguous) {
        QJsonObject data;
        data["fiberManifestAmbiguous"] = fiberLookup.ambiguous;
        data["normalManifestAmbiguous"] = normalLookup.ambiguous;
        throw AgentBridgeError{
            -32005, "Ambiguous Open Data manifest provenance", data};
    }
    const bool selectedFiberManifest =
        fiberManifestParam.isEmpty() && pkg &&
        !pkg->selectedFiberInferenceDataset().empty();
    const bool selectedNormalManifest =
        normalManifestParam.isEmpty() && pkg &&
        !pkg->selectedLasagnaDataset().empty();
    const bool selectedFiberNeedsIdentity =
        selectedFiberManifest && fiberLookup.matchedOpenDataEntry;
    const bool selectedNormalNeedsIdentity =
        selectedNormalManifest && normalLookup.matchedOpenDataEntry;
    if ((selectedFiberNeedsIdentity && !fiberLookup.coordinate) ||
        (selectedNormalNeedsIdentity && !normalLookup.coordinate)) {
        QJsonObject data;
        data["fiberManifestProvenanceMissing"] =
            selectedFiberNeedsIdentity && !fiberLookup.coordinate;
        data["normalManifestProvenanceMissing"] =
            selectedNormalNeedsIdentity && !normalLookup.coordinate;
        throw AgentBridgeError{
            -32005,
            "Selected Open Data manifest has incomplete coordinate provenance",
            data};
    }
    request.requireCoordinateIdentity =
        request.requireCoordinateIdentity || selectedFiberNeedsIdentity ||
        selectedNormalNeedsIdentity;
    const bool hasSelectedSourceView = pkg && state && state->currentVolume();
    const auto sourceCoordinate = hasSelectedSourceView
        ? vc3d::opendata::coordinateIdentityForVolume(
              *pkg, state->currentVolumeId())
        : std::nullopt;
    request.predictionCoordinate = fiberLookup.coordinate;
    request.normalCoordinate = normalLookup.coordinate;
    request.sourceCoordinate = sourceCoordinate;
    request.requireSourceCoordinateIdentity = hasSelectedSourceView;
    try {
        vc3d::opendata::validateOpenDataLasagnaMetricCoordinateSelection(
            fiberLookup.coordinate, normalLookup.coordinate, sourceCoordinate,
            hasSelectedSourceView);
    } catch (const std::exception& error) {
        QJsonObject data;
        data["detail"] = QString::fromUtf8(error.what());
        throw AgentBridgeError{-32005, "Coordinate identity mismatch", data};
    }

    request.errorThresholdBaseVoxels =
        p.value("errorThresholdBaseVoxels").toDouble(20.0);
    request.inferenceScaledownPower =
        p.value("inferenceScaledownPower").toInt(2);
    if (request.inferenceScaledownPower > 30) {
        QJsonObject data;
        data["param"] = "inferenceScaledownPower";
        throw AgentBridgeError{-32602, "inferenceScaledownPower must be in [0, 30]", data};
    }
    const double cacheGib = p.value("cacheGib").toDouble(8.0);
    request.cacheBytes = static_cast<std::size_t>(
        cacheGib * 1024.0 * 1024.0 * 1024.0);
    if (p.contains("voxelSizeUm"))
        request.voxelSizeUm = p.value("voxelSizeUm").toDouble();

    const QJsonObject trace = p.value("trace").toObject();
    request.trace.stepVoxels = trace.value("stepVoxels").toDouble(4.0);
    request.trace.coneAngleDegrees = trace.value("coneAngleDegrees").toDouble(25.0);
    request.trace.coneAngleStepDegrees = trace.value("coneAngleStepDegrees").toDouble(5.0);
    request.trace.coneGridSize = trace.value("coneGridSize").toInt(25);
    request.trace.beamWidth = trace.value("beamWidth").toInt(8);
    request.trace.beamPruneDistanceVoxels =
        trace.value("beamPruneDistanceVoxels").toDouble(1.0);
    request.trace.beamLookaheadSteps = trace.value("beamLookaheadSteps").toInt(2);
    request.trace.lazyLookahead = trace.value("lazyLookahead").toBool(true);
    request.trace.lookaheadParentCap = static_cast<std::size_t>(
        trace.value("lookaheadParentCap").toInt(32));
    request.trace.lookaheadRetryParentCap = static_cast<std::size_t>(
        trace.value("lookaheadRetryParentCap").toInt(0));
    request.trace.parallelThreads = trace.value("parallelThreads").toInt(0);
    request.trace.smoothnessWeight = trace.value("smoothnessWeight").toDouble(2.0);
    request.trace.smoothnessNormalWeight =
        trace.value("smoothnessNormalWeight").toDouble(0.1);
    request.trace.smoothnessTangentWeight =
        trace.value("smoothnessTangentWeight").toDouble(10.0);
    request.trace.smoothnessFreeAngleDegrees =
        trace.value("smoothnessFreeAngleDegrees").toDouble(0.0);
    request.trace.cumulativeSmoothnessSteps =
        trace.value("cumulativeSmoothnessSteps").toInt(4);
    request.trace.cumulativeSmoothnessTangentWeight =
        trace.value("cumulativeSmoothnessTangentWeight").toDouble(2.0);
    request.trace.maxStepFactor = trace.value("maxStepFactor").toDouble(3.0);

    struct WorkerResult {
        std::optional<vc::fiber_tracer::FiberTraceMetricResult> output;
        QString error;
        bool cancelled = false;
    };

    _fiberMetricCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancelToken = _fiberMetricCancel;
    const QString jobId = beginJob(
        QStringLiteral("fiber_metric"),
        QStringLiteral("fiber.trace_metric"),
        QStringLiteral("Native Fiber3D trace metric"),
        /*broadcastStart=*/true);
    auto* watcher = new QFutureWatcher<WorkerResult>(this);
    QPointer<AgentBridgeServer> self(this);
    connect(watcher, &QFutureWatcher<WorkerResult>::finished, this,
            [this, watcher, jobId]() {
                WorkerResult result = watcher->result();
                watcher->deleteLater();
                _fiberMetricCancel.reset();
                auto it = _activeJobs.find(QStringLiteral("fiber_metric"));
                if (it == _activeJobs.end() || it->id != jobId)
                    return;
                if (result.output) {
                    it->resultJson = fiberMetricResultJson(*result.output);
                    if (_window && _window->statusBar()) {
                        const auto& metric = result.output->metric;
                        _window->statusBar()->showMessage(
                            QStringLiteral(
                                "Fiber metric %1: %2 segment(s), %3 restart(s), "
                                "%4 restarts/kvx")
                                .arg(jobId)
                                .arg(metric.segmentCount)
                                .arg(metric.restartCount)
                                .arg(metric.restartsPerKvx, 0, 'g', 8),
                            60000);
                    }
                    finishJob(
                        QStringLiteral("fiber_metric"), true,
                        QStringLiteral("Fiber trace metric completed"), {});
                } else {
                    finishJob(
                        QStringLiteral("fiber_metric"), false,
                        result.error.isEmpty()
                            ? QStringLiteral("Fiber trace metric failed")
                            : result.error,
                        {});
                }
            });
    watcher->setFuture(QtConcurrent::run(
        [request = std::move(request), cancelToken, self, jobId]() mutable {
            WorkerResult result;
            try {
                auto progress = [self, jobId](
                    const vc::fiber_tracer::FiberTraceWholeFiberProgress& event) {
                    if (!self)
                        return;
                    const QJsonObject details{
                        {"completedSegments", event.completedSegments},
                        {"segmentCount", event.segmentCount},
                        {"currentSegment", event.currentSegment},
                        {"restartCount", event.restartCount},
                        {"restartsPerKvx", finiteJson(event.restartsPerKvx)},
                        {"status", QString::fromStdString(event.status)},
                    };
                    QMetaObject::invokeMethod(
                        self,
                        [self, jobId, details]() {
                            if (!self)
                                return;
                            auto it = self->_activeJobs.find(
                                QStringLiteral("fiber_metric"));
                            if (it == self->_activeJobs.end() || it->id != jobId)
                                return;
                            self->broadcastJobProgress(
                                it.value(), QStringLiteral("output"),
                                QStringLiteral("Tracing segment %1/%2")
                                    .arg(details.value("completedSegments").toInt())
                                    .arg(details.value("segmentCount").toInt()),
                                std::nullopt, details);
                        },
                        Qt::QueuedConnection);
                };
                result.output = vc::fiber_tracer::runFiberTraceMetric(
                    request, progress, {},
                    [cancelToken]() { return cancelToken->load(); });
            } catch (const std::exception& error) {
                result.cancelled = cancelToken->load();
                result.error = result.cancelled
                    ? QStringLiteral("Fiber trace metric cancelled")
                    : QString::fromUtf8(error.what());
            }
            return result;
        }));

    return QJsonObject{
        {"jobId", jobId},
        {"kind", "fiber.trace_metric"},
        {"source", "fiber_metric"},
    };
}
