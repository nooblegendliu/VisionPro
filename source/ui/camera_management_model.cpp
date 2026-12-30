#include "camera_management_model.hpp"

#include "communication_workspace.hpp"
#include "image_source_fields.hpp"
#include <visionpro/core/id_factory.hpp>
#include <QCoreApplication>
#include <algorithm>
#include <set>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
using namespace infrastructure;

namespace {
Diagnostic problem(std::string message, std::optional<ResourceId> id = {})
{
    Diagnostic d{ErrorCode::InvalidResource, Severity::Error, {}, std::move(message)};
    d.location.resource = id;
    return d;
}

bool same_definition(const ResourceDefinition& a, const ResourceDefinition& b)
{
    return a.id == b.id && a.name == b.name && a.camera_id == b.camera_id && a.kind == b.kind && a.location == b.location;
}

Node* source_node(Solution& draft, const CameraBindingTarget& target)
{
    auto flow = std::ranges::find(draft.workflows, target.workflow, &Workflow::id);
    if (flow == draft.workflows.end()) return nullptr;
    auto node = std::ranges::find(flow->nodes, target.node, &Node::id);
    if (node == flow->nodes.end() || !is_image_source(&*node) || target.slot.text() != "camera" ||
        source_enum(*node, "source_type", "Local") != "Camera" || source_enum(*node, "camera_input", "Acquire") != "Acquire")
        return nullptr;
    return &*node;
}

std::optional<ResourceId> bound_camera(const Node& node, SchemaId slot)
{
    const auto it = std::ranges::find(node.resources, slot, &NodeResourceBinding::slot);
    return it == node.resources.end() ? std::nullopt : std::optional{it->resource.id};
}
}

QString camera_kind_name(CameraKind kind)
{
    switch (kind) {
    case CameraKind::Hkr: return QObject::tr("HKR采集卡");
    case CameraKind::Global: return QObject::tr("全局相机");
    case CameraKind::Dalsa: return QObject::tr("Dalsa采集卡");
    case CameraKind::Matrox: return QObject::tr("Matrox采集卡");
    }
    return {};
}

Result<ResourceDefinition> CameraDraft::definition() const
{
    if (invalid) return *invalid;
    if (!id) return problem("采集卡表单不能作为运行设备。");
    if (original && !edited) {
        auto saved = *original;
        saved.name = name.toStdString();
        return saved;
    }
    if (serial.empty()) return problem("请先选择相机并连接设备。", id);
    auto config = camera_device_config(serial, strobe, acquisition, connection, base);
    if (auto* failure = std::get_if<Diagnostic>(&config)) {
        failure->location.resource = id;
        return *failure;
    }
    const auto adapter = simulated ? "visionpro.camera.simulated" : "visionpro.camera.mvs";
    return ResourceDefinition{*id, name.toStdString(), ResourceKind::Device,
        DeviceResource{source_key<SchemaId>(adapter), std::get<ConfigValue>(std::move(config))}, number};
}

void CameraDraft::set_target(std::string next, CameraLocator locator)
{
    if (serial != next || base.setup.profile.locator != locator) {
        // Retain the logical camera and its favourites, never program the replacement
        // with entries specific to a previous sensor.
        auto favorites = std::move(base.setup.profile.favorites);
        const bool load_user_set = base.setup.load_user_set;
        base = {};
        base.setup.load_user_set = load_user_set;
        base.setup.profile.favorites = std::move(favorites);
        base.setup.profile.locator = std::move(locator);
        serial = std::move(next);
        strobe = 0;
        edited = true;
    }
    if (!connection.enabled) { connection.enabled = true; edited = true; }
}

CameraManagementModel::CameraManagementModel(const Solution& initial)
    : original_cards_(initial.frame_grabber_cameras)
{
    for (const auto& r : initial.resources) {
        if (!is_camera_resource(r)) continue;
        auto number = resolve_camera_id(initial, r.id);
        CameraDraft item{CameraKind::Global, r.camera_id.value_or(0), QString::fromStdString(r.name)};
        item.id = r.id;
        item.original = r;
        item.simulated = std::get<DeviceResource>(r.location).adapter.text() == "visionpro.camera.simulated";
        const auto read = [&]<typename T>(Result<T> value, T& target) {
            if (auto* failure = std::get_if<Diagnostic>(&value)) {
                if (!item.invalid) item.invalid = *failure;
            } else target = std::get<T>(std::move(value));
        };
        read(std::move(number), item.number);
        read(camera_serial(r), item.serial);
        read(camera_strobe_channels(r), item.strobe);
        read(camera_acquisition_settings(r), item.acquisition);
        std::optional<CameraConnectionSettings> policy;
        std::optional<CameraBaseSettings> base;
        read(camera_connection_settings(r), policy);
        read(camera_draft_base_settings(r), base);
        if (policy) item.connection = *policy;
        if (base) item.base = std::move(*base);
        entries_.push_back(std::move(item));
    }
    for (const auto& card : original_cards_) {
        const auto kind = std::holds_alternative<HkrConfig>(card.config) ? CameraKind::Hkr :
            std::holds_alternative<DalsaConfig>(card.config) ? CameraKind::Dalsa : CameraKind::Matrox;
        CameraDraft item{kind, card.camera_id, QString::fromStdString(card.name)};
        item.card = card;
        entries_.insert(entries_.begin() + std::min<std::size_t>(card.order, entries_.size()), std::move(item));
    }
}

CameraDraft* CameraManagementModel::find(CameraId id)
{
    auto entry = std::ranges::find(entries_, id, &CameraDraft::number);
    return entry == entries_.end() || entry->removed ? nullptr : &*entry;
}

CameraDraft* CameraManagementModel::find(ResourceId id)
{
    auto it = std::ranges::find_if(entries_, [&](const auto& e) { return e.id == id; });
    return it == entries_.end() ? nullptr : &*it;
}

void CameraManagementModel::sync_unchanged(const ResourceDefinition& device)
{
    auto* entry = find(device.id);
    if (!entry || entry->removed || !entry->original || entry->edited || entry->invalid ||
        entry->original->location == device.location) return;
    // A compact edit (or undo) can only advance the base settings of the
    // same device. Leave target, trigger and connection conflicts for apply().
    const auto* previous = std::get_if<DeviceResource>(&entry->original->location);
    const auto* next = std::get_if<DeviceResource>(&device.location);
    if (!previous || !next || previous->adapter != next->adapter) return;
    auto serial = camera_serial(device);
    auto connection = camera_connection_settings(device);
    auto acquisition = camera_acquisition_settings(device);
    auto strobe = camera_strobe_channels(device);
    if (auto* s = std::get_if<std::string>(&serial); !s || *s != entry->serial) return;
    if (auto* c = std::get_if<std::optional<CameraConnectionSettings>>(&connection);
        !c || c->value_or(CameraConnectionSettings{}) != entry->connection) return;
    if (auto* a = std::get_if<std::optional<CameraAcquisitionSettings>>(&acquisition); !a || *a != entry->acquisition) return;
    if (auto* n = std::get_if<unsigned>(&strobe); !n || *n != entry->strobe) return;
    auto base = camera_base_settings(device);
    if (auto* settings = std::get_if<std::optional<CameraBaseSettings>>(&base)) {
        auto updated = settings->value_or(CameraBaseSettings{});
        if (updated.setup.profile.locator != entry->base.setup.profile.locator) return;
        entry->base = std::move(updated);
        entry->original->location = device.location;
    }
}

Result<ResourceDefinition> CameraManagementModel::with_feature(const ResourceDefinition& device,
    const CameraFeatureSetting& change, const CameraCapabilities& readback)
{
    auto result = device;
    auto base = camera_base_settings(device);
    auto serial = camera_serial(device);
    auto connection = camera_connection_settings(device);
    auto acquisition = camera_acquisition_settings(device);
    auto channels = camera_strobe_channels(device);
    for (auto* error : {std::get_if<Diagnostic>(&base), std::get_if<Diagnostic>(&serial),
             std::get_if<Diagnostic>(&connection), std::get_if<Diagnostic>(&acquisition), std::get_if<Diagnostic>(&channels)}) {
        if (error) return *error;
    }
    auto updated = std::get<std::optional<CameraBaseSettings>>(std::move(base)).value_or(CameraBaseSettings{});
    auto merged = merge_camera_feature(updated, change, readback);
    if (auto* error = std::get_if<Diagnostic>(&merged)) return *error;
    auto config = camera_device_config(std::get<std::string>(serial), std::get<unsigned>(channels),
        std::get<std::optional<CameraAcquisitionSettings>>(acquisition),
        std::get<std::optional<CameraConnectionSettings>>(connection), std::move(updated));
    if (auto* error = std::get_if<Diagnostic>(&config)) return *error;
    std::get<DeviceResource>(result.location).configuration = std::get<ConfigValue>(std::move(config));
    return result;
}

Result<CameraId> CameraManagementModel::add(CameraKind kind, const Solution& current)
{
    std::vector<CameraId> reserved;
    for (const auto& e : entries_) reserved.push_back(e.number);
    const auto next = allocate_camera_id(current, reserved);
    if (const auto* d = std::get_if<Diagnostic>(&next)) return *d;
    const auto number = std::get<CameraId>(next);
    const auto prefix = camera_kind_name(kind);
    auto name = prefix + QStringLiteral("1");
    for (int n = 2; std::ranges::any_of(entries_, [&](const auto& e) { return !e.removed && e.name == name; }); ++n)
        name = prefix + QString::number(n);
    CameraDraft entry{kind, number, name};
    if (kind == CameraKind::Global) {
        auto id = IdFactory::generate<ResourceId>();
        if (const auto* d = std::get_if<Diagnostic>(&id)) return *d;
        entry.id = std::get<ResourceId>(id);
        entry.acquisition = CameraAcquisitionSettings{CameraMode::Software};
    } else {
        auto id = IdFactory::generate<FrameGrabberCameraId>();
        if (const auto* d = std::get_if<Diagnostic>(&id)) return *d;
        entry.card = FrameGrabberCamera{std::get<FrameGrabberCameraId>(id), number, name.toStdString(), 0};
        if (kind == CameraKind::Dalsa) entry.card->config = DalsaConfig{};
        if (kind == CameraKind::Matrox) entry.card->config = MatroxConfig{};
    }
    entries_.push_back(std::move(entry));
    return number;
}

QString CameraManagementModel::check_name(CameraId number, const QString& name) const
{
    if (name.trimmed().isEmpty()) return QObject::tr("名称不能为空");
    for (const auto& e : entries_) {
        if (!e.removed && e.number != number && e.name == name.trimmed()) return QObject::tr("设备名称已被使用");
    }
    return {};
}

QString CameraManagementModel::rename(CameraId number, const QString& name)
{
    auto* item = find(number);
    if (!item) return QObject::tr("相机已被移除");
    if (const auto error = check_name(number, name); !error.isEmpty()) return error;
    item->name = name.trimmed();
    return {};
}

bool CameraManagementModel::erase(QWidget* parent, CameraId number, const Solution& current)
{
    auto* item = find(number);
    if (!item) return false;
    if (item->card) {
        if (communication_prompt(parent, QObject::tr("删除相机"), QObject::tr("确认删除“%1”及其配置？").arg(item->name),
                QObject::tr("确定")) != CommunicationAnswer::Accept) return false;
        if (std::ranges::find(original_cards_, item->card->id, &FrameGrabberCamera::id) != original_cards_.end())
            item->removed = true;
        else std::erase_if(entries_, [number](const auto& e) { return e.number == number; });
        return true;
    }
    auto scratch = current;
    auto result = apply(scratch, {}, {}, true);
    if (auto* d = std::get_if<Diagnostic>(&result)) {
        communication_notice(parent, QObject::tr("删除相机"), QString::fromStdString(d->message));
        return false;
    }
    const auto id = item->id;
    if (id && !device_reference_names(scratch, *id).isEmpty()) {
        if (!edit_device_removal(parent, scratch, *id, [&](const DeviceRemovalEdit& edit) {
            auto copy = scratch;
            if (std::holds_alternative<Diagnostic>(edit(copy))) return false;
            removals_.push_back(edit);
            return true;
        })) return false;
    } else {
        if (communication_prompt(parent, QObject::tr("删除相机"), QObject::tr("确认删除“%1”及其配置？").arg(item->name),
                QObject::tr("确定")) != CommunicationAnswer::Accept) return false;
        if (!item->original) {
            std::erase_if(entries_, [number](const auto& e) { return e.number == number; });
            return true;
        }
        removals_.push_back([key = *id](Solution& draft) -> Result<std::monostate> {
            if (!device_reference_names(draft, key).isEmpty()) return problem("该相机新增了引用，请重新检查。", key);
            std::erase_if(draft.resources, [key](const auto& r) { return r.id == key; });
            return std::monostate{};
        });
    }
    item->removed = true;
    return true;
}

bool CameraManagementModel::has_device_edits() const
{
    return std::ranges::any_of(entries_, [](const auto& item) {
        return item.id && (item.removed || item.edited || !item.original || item.name.toStdString() != item.original->name);
    });
}

Result<bool> CameraManagementModel::apply(Solution& draft, const std::optional<CameraBindingTarget>& origin,
    std::optional<ResourceId> selected, bool partial) const
{
    if (origin && selected) {
        const auto* node = source_node(draft, *origin);
        if (!node || bound_camera(*node, origin->slot) != origin->original)
            return problem("发起配置的图像源已变化，请重新打开相机管理。", selected);
    }
    bool changed = false;
    std::vector<FrameGrabberCamera> cards;
    std::uint32_t order{};
    for (const auto& item : entries_) {
        if (item.card) {
            if (!item.removed) {
                auto& card = cards.emplace_back(*item.card);
                card.name = item.name.toStdString();
                card.order = order++;
            }
            continue;
        }
        if (!item.removed) ++order;
        if (item.removed && item.original) {
            const auto it = std::ranges::find(draft.resources, *item.id, &ResourceDefinition::id);
            if (it == draft.resources.end() || !same_definition(*it, *item.original))
                return problem("待删除相机已被外部修改，请重新检查。", item.id);
            continue;
        }
        if (item.original && !item.edited && item.name.toStdString() == item.original->name && item.id != selected) continue;
        auto value = item.definition();
        if (const auto* d = std::get_if<Diagnostic>(&value)) {
            if (partial && !item.original) continue;
            return *d;
        }
        auto& next = std::get<ResourceDefinition>(value);
        const auto it = std::ranges::find(draft.resources, next.id, &ResourceDefinition::id);
        if (!item.original) {
            if (it != draft.resources.end()) return problem("新增相机标识已被使用。", item.id);
            draft.resources.push_back(std::move(next));
            changed = true;
        } else {
            if (it == draft.resources.end() || !same_definition(*it, *item.original))
                return problem("相机「" + item.original->name + "」已被外部修改，请重新检查。", item.id);
            if (!same_definition(*it, next)) { *it = std::move(next); changed = true; }
        }
    }
    // Older in-memory resources may not carry an explicit number. Freeze those
    // numbers before erasing a preceding row, just as the file loader does.
    if (!removals_.empty() || (!original_cards_.empty() && cards != original_cards_)) {
        auto existing = camera_id_catalog(draft);
        if (const auto* d = std::get_if<Diagnostic>(&existing)) return *d;
        const auto& ids = std::get<CameraIdCatalog>(existing);
        for (auto& r : draft.resources) {
            if (auto it = ids.find(r.id); it != ids.end()) r.camera_id = it->second;
        }
    }
    for (const auto& remove : removals_) {
        auto result = remove(draft);
        if (const auto* d = std::get_if<Diagnostic>(&result)) return *d;
        changed = true;
    }
    if (cards != original_cards_) {
        if (draft.frame_grabber_cameras != original_cards_)
            return problem("采集卡配置已被外部修改，请重新打开相机管理。");
        draft.frame_grabber_cameras = std::move(cards);
        changed = true;
    }
    if (partial) return changed;
    if (origin && selected) {
        auto* node = source_node(draft, *origin);
        if (!node || !std::ranges::any_of(draft.resources, [&](const auto& r) { return r.id == selected && is_camera_resource(r); }))
            return problem("关联相机或图像源已移除。", selected);
        if (bound_camera(*node, origin->slot) != selected) {
            const ResourceReference next{*selected, ResourceKind::Device, {}};
            auto binding = std::ranges::find(node->resources, origin->slot, &NodeResourceBinding::slot);
            if (binding == node->resources.end()) node->resources.push_back({origin->slot, next});
            else binding->resource = next;
            changed = true;
        }
    }
    std::set<std::string> names;
    for (const auto& r : draft.resources) {
        if (is_camera_resource(r) && !names.insert(r.name).second)
            return problem("相机名称重复，请重新命名。", r.id);
    }
    auto numbers = validate_frame_grabber_cameras(draft);
    if (const auto* d = std::get_if<Diagnostic>(&numbers)) return *d;
    return changed;
}
} // namespace visionpro::ui
