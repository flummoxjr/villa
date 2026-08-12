#include "agent_bridge/AgentBridgeServer.hpp"

namespace Params = AgentBridgeParams;
namespace Mcp = AgentBridgeMcpTools;

namespace {

AgentBridgeParam optionalVec3(const QString& name)
{
    return Params::optionalObject(
        name,
        {
            Params::requiredNumber(QStringLiteral("x")),
            Params::requiredNumber(QStringLiteral("y")),
            Params::requiredNumber(QStringLiteral("z")),
        });
}

}  // namespace


void AgentBridgeServer::registerLasagnaHandlers()
{
    const auto stringItems = AgentBridgeParam{.type = AgentBridgeParamType::String};
    const auto integerItems = AgentBridgeParam{
        .type = AgentBridgeParamType::Integer,
        .finite = true,
    };
    registerMethod(
        {
            .name = QStringLiteral("lasagna.service_status"),
            .mcp = Mcp::exact(QStringLiteral("vc3d_lasagna_service_status")),
        },
        [this](const QJsonValue& p) { return handleLasagnaServiceStatus(p); });

    registerMethod(
        {
            .name = QStringLiteral("lasagna.ensure_service"),
            .params = {
                Params::optionalString(QStringLiteral("pythonPath")),
                Params::optionalString(QStringLiteral("host")),
                Params::optionalInteger(QStringLiteral("port")),
            },
            .errors = {-32602, -32005},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_lasagna_ensure_service")),
        },
        [this](const QJsonValue& p) { return handleLasagnaEnsureService(p); });

    registerMethod(
        {
            .name = QStringLiteral("lasagna.list_datasets"),
            .errors = {-32005},
            .mcp = Mcp::exact(QStringLiteral("vc3d_lasagna_list_datasets")),
        },
        [this](const QJsonValue& p) { return handleLasagnaListDatasets(p); });

    registerMethod(
        {
            .name = QStringLiteral("lasagna.start_optimization"),
            .params = {
                Params::requiredStringEnum(
                    QStringLiteral("mode"),
                    {
                        QStringLiteral("reoptimize"),
                        QStringLiteral("new_model"),
                        QStringLiteral("offset"),
                        QStringLiteral("atlas"),
                    }),
                Params::optionalString(QStringLiteral("configPath")),
                optionalVec3(QStringLiteral("seed")),
                Params::optionalString(QStringLiteral("atlasPath")),
            },
            .errors = {-32602, -32000, -32004, -32005, -32007, -32009},
            .mcp = Mcp::snakeCase(
                QStringLiteral("vc3d_lasagna_start_optimization"),
                {QStringLiteral("wait")}),
        },
        [this](const QJsonValue& p) { return handleLasagnaStartOptimization(p); });

    registerMethod(
        {
            .name = QStringLiteral("lasagna.jobs"),
            .errors = {-32005},
            .mcp = Mcp::exact(QStringLiteral("vc3d_lasagna_jobs")),
        },
        [this](const QJsonValue& p) { return handleLasagnaJobs(p); });

    registerMethod(
        {
            .name = QStringLiteral("lasagna.cancel"),
            .params = {
                Params::optionalString(QStringLiteral("jobId")),
            },
            .errors = {-32602, -32007, -32005},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_lasagna_cancel")),
        },
        [this](const QJsonValue& p) { return handleLasagnaCancel(p); });

    registerMethod(
        {
            .name = QStringLiteral("lasagna.select_output_segment"),
            .params = {
                Params::requiredString(QStringLiteral("name")),
            },
            .errors = {-32602, -32000, -32007},
            .mcp = Mcp::exact(QStringLiteral("vc3d_lasagna_select_output")),
        },
        [this](const QJsonValue& p) {
            return handleLasagnaSelectOutputSegment(p);
        });

    registerMethod(
        {
            .name = QStringLiteral("lasagna.repeat_last"),
            .errors = {-32004, -32005, -32009, -32000},
            .mcp = Mcp::exact(
                QStringLiteral("vc3d_lasagna_repeat_last"),
                {QStringLiteral("wait")}),
        },
        [this](const QJsonValue& p) { return handleLasagnaRepeatLast(p); });

    registerMethod(
        {
            .name = QStringLiteral("workspace.switch"),
            .params = {
                Params::requiredStringEnum(
                    QStringLiteral("name"),
                    {
                        QStringLiteral("main"),
                        QStringLiteral("lasagna"),
                        QStringLiteral("spiral"),
                        QStringLiteral("fiber_slice"),
                    }),
            },
            .errors = {-32602, -32000},
            .mcp = Mcp::exact(QStringLiteral("vc3d_switch_workspace")),
        },
        [this](const QJsonValue& p) { return handleWorkspaceSwitch(p); });

    registerMethod(
        {
            .name = QStringLiteral("manager.status"),
            .errors = {-32005, -32006},
            .mcp = Mcp::exact(QStringLiteral("vc3d_manager_status")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("status"), p);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.catalog_refresh"),
            .errors = {-32005, -32006},
            .mcp = Mcp::exact(QStringLiteral("vc3d_manager_refresh_catalog")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("catalog-refresh"), p, 60000);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.volumes"),
            .params = {
                Params::optionalString(QStringLiteral("sampleId")),
                Params::optionalString(QStringLiteral("format")),
                Params::optionalInteger(QStringLiteral("sourceLevel"), 0),
                Params::optionalBoolean(QStringLiteral("allowNetwork"), true),
            },
            .errors = {-32602, -32005, -32006},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_manager_list_volumes")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("volumes"), p, 60000);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.snapshots"),
            .params = {Params::optionalStringEnum(
                QStringLiteral("backend"),
                {QStringLiteral("fiber3d"), QStringLiteral("lasagna")})},
            .errors = {-32602, -32005, -32006},
            .mcp = Mcp::exact(QStringLiteral("vc3d_manager_list_snapshots")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("snapshots"), p, 60000);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.prefetch"),
            .params = {
                Params::requiredString(QStringLiteral("volume")),
                Params::requiredInteger(QStringLiteral("scale")),
                Params::optionalArray(QStringLiteral("bboxXyzxyz"), integerItems),
                Params::optionalInteger(QStringLiteral("workers"), 64),
                Params::optionalStringEnum(
                    QStringLiteral("order"),
                    {QStringLiteral("z"), QStringLiteral("morton"), QStringLiteral("random")},
                    QStringLiteral("z")),
                Params::optionalBoolean(QStringLiteral("remoteInventory"), true),
            },
            .errors = {-32602, -32005, -32006, -32007, -32009},
            .mcp = Mcp::snakeCase(
                QStringLiteral("vc3d_manager_prefetch"),
                {QStringLiteral("wait")}),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("prefetch"), p, 60000);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.inference_run"),
            .params = {
                Params::requiredString(QStringLiteral("snapshot")),
                Params::requiredString(QStringLiteral("volume")),
                Params::requiredInteger(QStringLiteral("scale")),
                Params::optionalStringEnum(
                    QStringLiteral("backend"),
                    {QStringLiteral("fiber3d"), QStringLiteral("lasagna")}),
                Params::requiredStringEnum(
                    QStringLiteral("sourceMode"),
                    {QStringLiteral("on_demand"), QStringLiteral("region_prefetch"),
                     QStringLiteral("full_prefetch")}),
                Params::optionalArray(QStringLiteral("bboxXyzxyz"), integerItems),
                Params::optionalInteger(QStringLiteral("workers"), 64),
                Params::optionalStringEnum(
                    QStringLiteral("order"),
                    {QStringLiteral("z"), QStringLiteral("morton"), QStringLiteral("random")},
                    QStringLiteral("z")),
                Params::optionalBoolean(QStringLiteral("remoteInventory"), true),
                Params::optionalString(QStringLiteral("legacyConfig")),
                Params::optionalArray(QStringLiteral("extraArgs"), stringItems),
            },
            .errors = {-32602, -32005, -32006, -32007, -32009},
            .mcp = Mcp::snakeCase(
                QStringLiteral("vc3d_manager_run_inference"),
                {QStringLiteral("wait")}),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("inference-run"), p, 60000);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.training_run"),
            .params = {
                Params::requiredStringEnum(
                    QStringLiteral("backend"),
                    {QStringLiteral("fiber3d"), QStringLiteral("lasagna")}),
                Params::requiredString(QStringLiteral("configPath")),
                Params::optionalString(QStringLiteral("resumePath")),
                Params::optionalArray(QStringLiteral("deviceIds"), stringItems),
                Params::optionalInteger(QStringLiteral("processes"), 1),
                Params::optionalArray(QStringLiteral("extraArgs"), stringItems),
            },
            .errors = {-32602, -32005, -32006, -32007, -32009},
            .mcp = Mcp::snakeCase(
                QStringLiteral("vc3d_manager_run_training"),
                {QStringLiteral("wait")}),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("training-run"), p, 60000);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.runs"),
            .params = {
                Params::optionalStringEnum(
                    QStringLiteral("kind"),
                    {QStringLiteral("prefetch"), QStringLiteral("inference"),
                     QStringLiteral("training")}),
                Params::optionalStringEnum(
                    QStringLiteral("backend"),
                    {QStringLiteral("fiber3d"), QStringLiteral("lasagna")}),
                Params::optionalString(QStringLiteral("status")),
                Params::optionalInteger(QStringLiteral("limit"), 50),
            },
            .errors = {-32602, -32005, -32006},
            .mcp = Mcp::exact(QStringLiteral("vc3d_manager_list_runs")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("runs"), p);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.run_status"),
            .params = {
                Params::requiredString(QStringLiteral("runId")),
                Params::optionalInteger(QStringLiteral("tailLines"), 0),
            },
            .errors = {-32602, -32005, -32006, -32007},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_manager_get_run")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("run-status"), p);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.run_cancel"),
            .params = {Params::requiredString(QStringLiteral("runId"))},
            .errors = {-32602, -32005, -32006, -32007},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_manager_cancel_run")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("run-cancel"), p);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.validate_run"),
            .params = {Params::requiredString(QStringLiteral("runId"))},
            .errors = {-32602, -32005, -32006, -32007, -32009},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_manager_validate_run")),
        },
        [this](const QJsonValue& p) {
            return handleManagerMachine(QStringLiteral("validate-run"), p, 60000);
        });
    registerMethod(
        {
            .name = QStringLiteral("manager.attach_run"),
            .params = {
                Params::requiredString(QStringLiteral("runId")),
                Params::optionalBoolean(QStringLiteral("select"), true),
            },
            .errors = {-32602, -32000, -32005, -32006, -32007, -32009},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_manager_attach_run")),
        },
        [this](const QJsonValue& p) { return handleManagerAttachRun(p); });
    registerMethod(
        {
            .name = QStringLiteral("lasagna.attach_manifest"),
            .params = {
                Params::requiredString(QStringLiteral("location")),
                Params::requiredStringEnum(
                    QStringLiteral("role"),
                    {QStringLiteral("regular"), QStringLiteral("fiber_inference")}),
                Params::optionalBoolean(QStringLiteral("select"), true),
            },
            .errors = {-32602, -32000, -32004, -32005, -32007, -32009},
            .mcp = Mcp::snakeCase(QStringLiteral("vc3d_attach_lasagna_manifest")),
        },
        [this](const QJsonValue& p) { return handleLasagnaAttachManifest(p); });
}
