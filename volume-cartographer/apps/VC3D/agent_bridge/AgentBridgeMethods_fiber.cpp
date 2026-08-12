#include "agent_bridge/AgentBridgeServer.hpp"

namespace Params = AgentBridgeParams;
namespace Mcp = AgentBridgeMcpTools;

namespace {

AgentBridgeParam fiberId(const QString& name, bool required = true)
{
    AgentBridgeParam param = Params::optionalString(name);
    param.alternateTypes = {AgentBridgeParamType::Integer};
    param.required = required;
    return param;
}

AgentBridgeParam nonNegativeIndex(const QString& name)
{
    AgentBridgeParam param = Params::optionalInteger(name);
    param.minimum = 0;
    return param;
}

AgentBridgeParam positiveScale()
{
    AgentBridgeParam param =
        Params::optionalNumber(QStringLiteral("scale"), 1.0);
    param.minimum = 0.0;
    param.exclusiveMinimum = true;
    return param;
}

AgentBridgeParam numberAtLeast(const QString& name, double defaultValue,
                               double minimum, bool exclusive = false)
{
    AgentBridgeParam param = Params::optionalNumber(name, defaultValue);
    param.minimum = minimum;
    param.exclusiveMinimum = exclusive;
    return param;
}

AgentBridgeParam integerAtLeast(const QString& name, int defaultValue,
                                int minimum)
{
    AgentBridgeParam param = Params::optionalInteger(name, defaultValue);
    param.minimum = minimum;
    return param;
}

}  // namespace


void AgentBridgeServer::registerFiberHandlers()
{
    registerMethod(
        {
            .name = QStringLiteral("fiber.launch"),
            .params = {
                Params::nullable(
                    Params::optionalString(QStringLiteral("viewer"))),
                Params::requiredObject(
                    QStringLiteral("position"),
                    {
                        Params::requiredNumber(QStringLiteral("x")),
                        Params::requiredNumber(QStringLiteral("y")),
                        Params::optionalNumber(QStringLiteral("z")),
                    }),
                Params::optionalStringEnum(
                    QStringLiteral("space"),
                    {
                        QStringLiteral("volume"),
                        QStringLiteral("scene"),
                    },
                    QStringLiteral("volume")),
                Params::optionalBoolean(
                    QStringLiteral("replaceOwning"),
                    true),
            },
            .errors = {
                -32602, -32000, -32010, -32001, -32002, -32003, -32005, -32009,
            },
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_fiber_launch")),
        },
        [this](const QJsonValue& p) { return handleFiberLaunch(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.list"),
            .errors = {-32000, -32010},
            .mcp = Mcp::exact(QStringLiteral("vc3d_fiber_list")),
        },
        [this](const QJsonValue& p) { return handleFiberList(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.open"),
            .params = {
                fiberId(QStringLiteral("fiberId")),
                nonNegativeIndex(QStringLiteral("controlPointIndex")),
                nonNegativeIndex(QStringLiteral("linePointIndex")),
                Params::optionalArray(
                    QStringLiteral("span"),
                    nonNegativeIndex(QString())),
            },
            .errors = {-32602, -32000, -32010, -32007, -32005},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_fiber_open")),
        },
        [this](const QJsonValue& p) { return handleFiberOpen(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.set_follow"),
            .params = {
                Params::requiredBoolean(QStringLiteral("enabled")),
            },
            .errors = {-32602, -32000, -32010, -32007},
            .mcp = Mcp::exact(QStringLiteral("vc3d_fiber_set_follow")),
        },
        [this](const QJsonValue& p) { return handleFiberSetFollow(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.save"),
            .errors = {-32000, -32010, -32005},
            .mcp = Mcp::exact(QStringLiteral("vc3d_fiber_save")),
        },
        [this](const QJsonValue& p) { return handleFiberSave(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.delete"),
            .params = {
                Params::requiredArray(
                    QStringLiteral("fiberIds"),
                    fiberId(QString(), false)),
            },
            .errors = {-32602, -32000, -32010, -32007, -32005},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_fiber_delete")),
        },
        [this](const QJsonValue& p) { return handleFiberDelete(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.set_tag"),
            .params = {
                fiberId(QStringLiteral("fiberId")),
                Params::requiredString(QStringLiteral("tag")),
                Params::requiredBoolean(QStringLiteral("enabled")),
            },
            .errors = {-32602, -32000, -32010, -32007, -32005},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_fiber_set_tag")),
        },
        [this](const QJsonValue& p) { return handleFiberSetTag(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.create_atlas"),
            .params = {
                fiberId(QStringLiteral("fiberId")),
            },
            .errors = {-32602, -32000, -32010, -32007, -32005},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_fiber_create_atlas")),
        },
        [this](const QJsonValue& p) { return handleFiberCreateAtlas(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.export"),
            .params = {
                Params::requiredString(QStringLiteral("path")),
                positiveScale(),
            },
            .errors = {-32602, -32000, -32010, -32005},
            .mcp = Mcp::exact(QStringLiteral("vc3d_fiber_export")),
        },
        [this](const QJsonValue& p) { return handleFiberExport(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.import"),
            .params = {
                Params::requiredString(QStringLiteral("path")),
                positiveScale(),
            },
            .errors = {-32602, -32000, -32010, -32007, -32005},
            .mcp = Mcp::exact(QStringLiteral("vc3d_fiber_import")),
        },
        [this](const QJsonValue& p) { return handleFiberImport(p); });

    registerMethod(
        {
            .name = QStringLiteral("fiber.trace_metric"),
            .params = {
                fiberId(QStringLiteral("fiberId"), false),
                Params::optionalString(QStringLiteral("fiberLocation")),
                Params::optionalString(QStringLiteral("fiberManifestLocation")),
                Params::optionalString(QStringLiteral("normalManifestLocation")),
                Params::optionalString(QStringLiteral("remoteCacheDir")),
                Params::optionalNumber(QStringLiteral("voxelSizeUm")),
                numberAtLeast(QStringLiteral("errorThresholdBaseVoxels"), 20.0, 0.0),
                numberAtLeast(QStringLiteral("cacheGib"), 8.0, 0.0, true),
                integerAtLeast(QStringLiteral("inferenceScaledownPower"), 2, 0),
                Params::optionalObject(
                    QStringLiteral("trace"),
                    {
                        numberAtLeast(QStringLiteral("stepVoxels"), 4.0, 0.0, true),
                        numberAtLeast(QStringLiteral("coneAngleDegrees"), 25.0, 0.0),
                        numberAtLeast(QStringLiteral("coneAngleStepDegrees"), 5.0, 0.0),
                        integerAtLeast(QStringLiteral("coneGridSize"), 25, 1),
                        integerAtLeast(QStringLiteral("beamWidth"), 8, 1),
                        numberAtLeast(QStringLiteral("beamPruneDistanceVoxels"), 1.0, 0.0),
                        integerAtLeast(QStringLiteral("beamLookaheadSteps"), 2, 1),
                        Params::optionalBoolean(QStringLiteral("lazyLookahead"), true),
                        integerAtLeast(QStringLiteral("lookaheadParentCap"), 32, 0),
                        integerAtLeast(QStringLiteral("lookaheadRetryParentCap"), 0, 0),
                        integerAtLeast(QStringLiteral("parallelThreads"), 0, 0),
                        numberAtLeast(QStringLiteral("smoothnessWeight"), 2.0, 0.0),
                        numberAtLeast(QStringLiteral("smoothnessNormalWeight"), 0.1, 0.0),
                        numberAtLeast(QStringLiteral("smoothnessTangentWeight"), 10.0, 0.0),
                        numberAtLeast(QStringLiteral("smoothnessFreeAngleDegrees"), 0.0, 0.0),
                        integerAtLeast(QStringLiteral("cumulativeSmoothnessSteps"), 4, 1),
                        numberAtLeast(QStringLiteral("cumulativeSmoothnessTangentWeight"), 2.0, 0.0),
                        numberAtLeast(QStringLiteral("maxStepFactor"), 3.0, 0.0, true),
                    }),
            },
            .errors = {-32602, -32000, -32001, -32004, -32007, -32005, -32010},
            .mcp = Mcp::snakeCase(
                QStringLiteral("vc3d_fiber_trace_metric"),
                {QStringLiteral("wait")}),
        },
        [this](const QJsonValue& p) { return handleFiberTraceMetric(p); });
}
