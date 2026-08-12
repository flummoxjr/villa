#pragma once

#include <QObject>
#include <QString>

#include <functional>
#include <string>
#include <vector>

#include "vc/core/types/VolumePkg.hpp"
#include "vc/core/util/RemoteAuth.hpp"
#include "vc/lasagna/Dataset.hpp"

class CWindow;
class Volume;

enum class VolumeAttachmentSelection {
    PreserveCurrent,
    SelectAttached,
};

enum class VolumeAttachmentPresentation {
    Silent,
    Interactive,
};

enum class VolumeAttachmentPreparationFailure {
    None,
    NoProject,
    InvalidLocation,
    RemoteConfiguration,
};

struct VolumeAttachmentRequest {
    QString location;
    std::vector<std::string> tags;
    vc::HttpAuth auth;
    QString remoteCacheRoot;
    VolumeAttachmentSelection selection{VolumeAttachmentSelection::PreserveCurrent};
};

struct VolumeAttachmentOutcome {
    bool success{false};
    bool alreadyAttached{false};
    QString error;
    QString volumeId;
    QString location;
    QString projectPath;
};

struct LasagnaAttachmentPreparation {
    QString error;
    std::vector<VolumePkg::PreparedVolumeAttachment> volumes;
};

class VolumeAttachmentController final : public QObject
{
public:
    explicit VolumeAttachmentController(CWindow* window);

    bool prepare(
        const QString& location,
        std::vector<std::string> tags,
        VolumeAttachmentPresentation presentation,
        VolumeAttachmentRequest* request,
        QString* errorMessage = nullptr,
        VolumeAttachmentPreparationFailure* failure = nullptr);
    bool start(
        VolumeAttachmentRequest request,
        std::function<void(const VolumeAttachmentOutcome&)> onFinished,
        QString* errorMessage = nullptr);
    bool inFlight() const;

    // Presentation-neutral preparation shared by GUI and automation. The
    // caller commits the returned volumes transactionally on the GUI thread.
    static LasagnaAttachmentPreparation prepareLasagnaDataset(
        const QString& location,
        const vc::lasagna::LasagnaDatasetOpenOptions& openOptions,
        bool fiberInference);

    bool resolveRemoteAuth(
        const QString& url,
        vc::HttpAuth* authOut,
        QString* errorMessage = nullptr) const;
    QString remoteCacheDirectory(VolumeAttachmentPresentation presentation);

private:
    struct TaskResult;

    QString configuredRemoteCacheDirectory() const;
    QString suggestedRemoteCacheDirectory() const;

    CWindow* _window{nullptr};
    bool _inFlight{false};
};
