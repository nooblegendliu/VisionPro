#include "camera_tuning.hpp"
#include "background_result.hpp"
#include "camera_management_dialog.hpp"
#include "camera_management_model.hpp"
#include "control_scene.hpp"
#include "run_controller.hpp"

#include <algorithm>

namespace visionpro::ui {
using namespace core;
using namespace infrastructure;

namespace {
struct Reply {
    std::optional<CameraCapabilities> features;
    std::optional<Diagnostic> error;
};

template<class Session>
Result<Reply> run_command(const Session& session, const std::optional<CameraFeatureSetting>& change,
    std::stop_token stop)
{
    if (stop.stop_requested() || !session->same_connection())
        return Diagnostic{ErrorCode::SourceCancelled, Severity::Error, {}, "相机连接已失效。"};
    Reply reply;
    if (change) {
        auto applied = session->write_feature(*change, stop);
        if (auto* error = std::get_if<Diagnostic>(&applied)) reply.error = *error;
        else reply.features = std::get<CameraCapabilities>(std::move(applied));
    } else {
        auto saved = session->save_user_set();
        if (auto* error = std::get_if<Diagnostic>(&saved)) reply.error = *error;
    }
    // An SDK timeout can mean that the write reached the camera. Read back,
    // never resend. An explicit save is not part of a feature refresh.
    if (!reply.features && !stop.stop_requested() && session->same_connection()) {
        auto read = session->refresh_features();
        if (auto* caps = std::get_if<CameraCapabilities>(&read)) reply.features = std::move(*caps);
        else if (!reply.error) reply.error = std::get<Diagnostic>(std::move(read));
    }
    return reply;
}
} // namespace

CameraTuning::CameraTuning(ControlScene& scene, ControlGraphModel& model, RunController& controller)
    : QObject(&scene), scene_(scene), model_(model), controller_(controller) {}

CameraTuning::~CameraTuning() { stop_.request_stop(); }

void CameraTuning::attach(CameraManagementDialog* dialog) { dialog_ = dialog; }

const ResourceDefinition* CameraTuning::current(ResourceId id) const
{
    const auto& devices = model_.draft().resources;
    const auto found = std::ranges::find(devices, id, &ResourceDefinition::id);
    return found != devices.end() && workflow::is_camera_resource(*found) ? &*found : nullptr;
}

template<class Session>
void CameraTuning::execute(ResourceId id, Session access, std::optional<Change> change, std::stop_token stop, Completion done)
{
    if (!pending_.insert(id).second) return;
    const auto generation = controller_.document_generation();
    const auto owner = controller_.existing_device_manager();
    emit started(id);
    on_worker(this, [access, stop, change] { return run_command(access, change, stop); },
        [this, id, access, generation, owner, stop, done = std::move(done)](Result<Reply> outcome) {
        pending_.erase(id);
        if (generation != controller_.document_generation() || controller_.existing_device_manager() != owner) return;
        QString message;
        const Features* caps{};
        if (stop.stop_requested() || !access->same_connection()) {
            message = tr("相机连接已失效。");
        } else if (const auto* error = std::get_if<Diagnostic>(&outcome)) {
            message = QString::fromStdString(error->message);
        } else {
            auto& reply = std::get<Reply>(outcome);
            if (reply.error) message = QString::fromStdString(reply.error->message);
            if (reply.features) caps = &*reply.features;
        }
        if (!stop.stop_requested()) done(caps, message);
        emit finished(id, message);
    });
}

void CameraTuning::submit(ResourceId id, const Setup& session, std::optional<Change> change,
    std::stop_token token, Completion done)
{
    execute(id, session, std::move(change), token, std::move(done));
}

void CameraTuning::write_result(const ResourceDefinition& observed, const Access& access, const Change& change)
{
    const auto id = observed.id;
    if (busy(id)) return;
    const auto* target = current(id);
    if (!target || target->location != observed.location || !access || !access->same_connection()) {
        emit finished(id, tr("相机已变化，请刷新后再试。"));
        return;
    }
    if (dialog_ && dialog_->isVisible() && dialog_->write_from_results(*target, change)) return;
    execute(id, access, change, stop_.get_token(), [this, before = *target, change](const Features* caps, const QString& error) {
        if (!caps || !error.isEmpty()) return;
        const auto* live = current(before.id);
        if (!live || live->location != before.location) return;
        auto merged = CameraManagementModel::with_feature(*live, change, *caps);
        if (auto* failure = std::get_if<Diagnostic>(&merged)) { emit controller_.operation_failed(*failure); return; }
        const auto& updated = std::get<ResourceDefinition>(merged);
        if (live->location == updated.location) return;
        scene_.edit_draft(tr("修改相机参数 · %1").arg(QString::fromStdString(change.key)),
            [&](workflow::Solution& draft) -> Result<std::monostate> {
                auto it = std::ranges::find(draft.resources, before.id, &ResourceDefinition::id);
                if (it == draft.resources.end() || it->location != before.location)
                    return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, {}, "相机配置已更改。"};
                it->location = updated.location;
                return std::monostate{};
            });
    });
}
} // namespace visionpro::ui
