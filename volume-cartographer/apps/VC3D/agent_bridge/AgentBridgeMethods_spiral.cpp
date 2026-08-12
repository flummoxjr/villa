#include "agent_bridge/AgentBridgeServer.hpp"

namespace Params = AgentBridgeParams;
namespace Mcp = AgentBridgeMcpTools;

namespace {
AgentBridgeParam opaqueObject(const QString& name, bool required = false)
{
    AgentBridgeParam param = Params::optionalObject(name, {});
    param.required = required;
    return param;
}

AgentBridgeParam positiveInteger(const QString& name)
{
    AgentBridgeParam param = Params::requiredInteger(name);
    param.minimum = 1;
    return param;
}

AgentBridgeParam eventCursor()
{
    AgentBridgeParam param{
        .name = QStringLiteral("cursor"),
        .type = AgentBridgeParamType::Integer,
        .finite = true,
        .minimum = 0,
        .maximum = 9007199254740991.0,
        .defaultValue = 0,
    };
    return param;
}

QStringList asyncWait()
{
    return {QStringLiteral("wait")};
}
} // namespace

void AgentBridgeServer::registerSpiralHandlers()
{
    registerMethod(
        {.name = QStringLiteral("spiral.status"),
         .errors = {-32005},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_status"))},
        [this](const QJsonValue& p) { return handleSpiralStatus(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.profiles"),
         .errors = {-32005},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_list_profiles"))},
        [this](const QJsonValue& p) { return handleSpiralProfiles(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.connect"),
         .params = {
             Params::optionalString(QStringLiteral("profileId")),
             Params::optionalStringEnum(QStringLiteral("mode"),
                 {QStringLiteral("local"), QStringLiteral("direct"), QStringLiteral("ssh")}),
             Params::optionalString(QStringLiteral("endpoint")),
             Params::optionalString(QStringLiteral("sshDestination")),
             Params::optionalInteger(QStringLiteral("remoteServicePort")),
             Params::optionalString(QStringLiteral("datasetRoot")),
             Params::optionalString(QStringLiteral("outputRoot")),
             Params::optionalString(QStringLiteral("cacheRoot")),
             Params::optionalString(QStringLiteral("localRootPrefix")),
             Params::optionalStringEnum(QStringLiteral("credentialSource"),
                 {QStringLiteral("default"), QStringLiteral("environment"),
                  QStringLiteral("file"), QStringLiteral("ssh_auto")},
                 QStringLiteral("default")),
             Params::optionalString(QStringLiteral("credentialRef")),
         },
         .errors = {-32602, -32004, -32005, -32007},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_connect"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralConnect(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.disconnect"),
         .params = {Params::optionalBoolean(QStringLiteral("force"), false)},
         .errors = {-32602, -32005, -32010},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_disconnect"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralDisconnect(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.reconnect"),
         .errors = {-32004, -32005, -32007},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_reconnect"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralReconnect(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.configuration"),
         .errors = {-32005},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_get_configuration"))},
        [this](const QJsonValue& p) { return handleSpiralConfiguration(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.dataset"),
         .errors = {-32005},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_get_dataset"))},
        [this](const QJsonValue& p) { return handleSpiralDataset(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.events"),
         .params = {eventCursor(), Params::optionalInteger(QStringLiteral("limit"), 100)},
         .errors = {-32602, -32005},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_list_events"))},
        [this](const QJsonValue& p) { return handleSpiralEvents(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.operation_status"),
         .params = {Params::requiredString(QStringLiteral("operationId"))},
         .errors = {-32602, -32005, -32007},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_get_operation"))},
        [this](const QJsonValue& p) { return handleSpiralOperationStatus(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.operation_cancel"),
         .params = {Params::requiredString(QStringLiteral("operationId"))},
         .errors = {-32602, -32005, -32007, -32010},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_cancel_operation"))},
        [this](const QJsonValue& p) { return handleSpiralOperationCancel(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.rebuild"),
         .params = {Params::requiredBoolean(QStringLiteral("confirm")),
                    Params::optionalBoolean(QStringLiteral("defaults")),
                    opaqueObject(QStringLiteral("request"))},
         .errors = {-32602, -32004, -32005, -32010},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_rebuild"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralRebuild(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.run"),
         .params = {positiveInteger(QStringLiteral("iterations")),
                    opaqueObject(QStringLiteral("influenceConfig")),
                    opaqueObject(QStringLiteral("runConfig")),
                    opaqueObject(QStringLiteral("inputs"))},
         .errors = {-32602, -32004, -32005},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_run"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralRun(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.stop"),
         .errors = {-32004, -32005, -32010},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_stop"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralStop(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.preview_export"),
         .errors = {-32004, -32005, -32010},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_export_preview"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralPreviewExport(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.checkpoint_save"),
         .params = {Params::requiredString(QStringLiteral("name"))},
         .errors = {-32602, -32004, -32005, -32010},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_save_checkpoint"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralCheckpointSave(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.checkpoint_download"),
         .params = {Params::requiredString(QStringLiteral("localPath"))},
         .errors = {-32602, -32004, -32005, -32007},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_download_checkpoint"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralCheckpointDownload(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.checkpoint_load"),
         .params = {Params::optionalString(QStringLiteral("hostPath")),
                    Params::optionalString(QStringLiteral("localPath")),
                    Params::optionalBoolean(QStringLiteral("allowRebuild"), false)},
         .errors = {-32602, -32004, -32005, -32007, -32010},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_load_checkpoint"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralCheckpointLoad(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.input_upload"),
         .params = {Params::requiredStringEnum(QStringLiteral("kind"),
                        {QStringLiteral("patch"), QStringLiteral("fiber"),
                         QStringLiteral("pcl")}),
                    Params::requiredString(QStringLiteral("localPath")),
                    Params::requiredString(QStringLiteral("inputId")),
                    Params::optionalString(QStringLiteral("role"))},
         .errors = {-32602, -32004, -32005, -32007},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_upload_input"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralInputUpload(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.input_remove"),
         .params = {Params::requiredStringEnum(QStringLiteral("kind"),
                        {QStringLiteral("patch"), QStringLiteral("fiber"),
                         QStringLiteral("pcl")}),
                    Params::requiredString(QStringLiteral("inputId"))},
         .errors = {-32602, -32004, -32005, -32007, -32010},
         .mcp = Mcp::snakeCase(QStringLiteral("vc3d_spiral_remove_input"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralInputRemove(p); });
    registerMethod(
        {.name = QStringLiteral("spiral.inputs_commit"),
         .errors = {-32004, -32005, -32010},
         .mcp = Mcp::exact(QStringLiteral("vc3d_spiral_commit_inputs"), asyncWait())},
        [this](const QJsonValue& p) { return handleSpiralInputsCommit(p); });
}
