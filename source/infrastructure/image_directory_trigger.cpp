#include <visionpro/infrastructure/image_directory_trigger.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/core/shared_data.hpp>
#include "windows_path.hpp"

#include <algorithm>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace workflow;
namespace fs = std::filesystem;

const BindingSource* parameter(const Node& node, std::string_view name)
{
    for (const auto& binding : node.bindings) {
        const auto* id = std::get_if<ParameterId>(&binding.target);
        if (id && id->text() == name && binding.sources.size() == 1) { return &binding.sources.front(); }
    }
    return nullptr;
}

bool watches(const Node& node)
{
    const auto* type = std::get_if<ToolConfiguration>(&node.configuration);
    if (!node.enabled || !type || type->type.text() != "visionpro.image.source") { return false; }
    const auto* mode = std::get_if<ConfigValue>(parameter(node, "source_type"));
    const auto enabled = [&](std::string_view field) {
        const auto* value = std::get_if<ConfigValue>(parameter(node, field));
        return value && value->as_bool() && *value->as_bool();
    };
    return (!mode || (mode->as_enum() && mode->as_enum()->text() == "Local"))
        && enabled("subscribe_folder") && enabled("trigger_flow");
}

Diagnostic issue(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

Result<std::string> folder(const Node& node, const WorkflowSession& session)
{
    const auto* source = parameter(node, "folder_path");
    if (const auto* fixed = std::get_if<ConfigValue>(source); fixed && fixed->as_string()) { return *fixed->as_string(); }
    if (const auto* global = std::get_if<GlobalReference>(source); global && global->selector.empty()) {
        auto service = session.shared_preview();
        if (const auto* error = std::get_if<Diagnostic>(&service)) { return *error; }
        auto read = std::get<std::shared_ptr<const SharedData>>(service)->read(global->variable);
        if (const auto* error = std::get_if<Diagnostic>(&read)) { return *error; }
        const auto& entry = std::get<GlobalVariableEntry>(read);
        if ((!global->required_revision || entry.revision == *global->required_revision) && entry.current_value.as_string()) {
            return *entry.current_value.as_string();
        }
    }
    auto bad = issue(ErrorCode::InvalidBinding, "Arming a directory needs an absolute path or an available global String before the run starts.");
    bad.location.node = node.id;
    return bad;
}

struct Listing {
    fs::path root;
    std::map<fs::path, std::optional<LocalImageVersion>> members;
    bool contains(const fs::path& file, const std::optional<LocalImageVersion>& version) const {
        const auto it = members.find(file);
        return it != members.end() && it->second == version;
    }
};
using Directories = std::map<NodeId, Listing>;
using Member = std::pair<NodeId, fs::path>;
struct Ready {
    Member member;
    LocalImageVersion version;
};
constexpr std::size_t max_pending = 256;
constexpr auto write_budget = std::chrono::seconds(5);
}

struct ImageDirectoryTrigger::Impl {
    std::shared_ptr<WorkflowSession> session;
    ConfigSnapshot snapshot;
    WorkflowId workflow;
    std::shared_ptr<TriggerControl> source;
    Directories baseline, pending;
    std::int64_t batch{};
    std::mutex mutex;
    std::deque<Ready> ready{};
    std::map<Member, std::chrono::steady_clock::time_point> waiting{};
    bool overflow_reported{};

    Result<Directories> scan() const {
        Directories scanned;
        for (const auto& node : find_workflow(snapshot.solution(), workflow)->nodes) {
            if (!watches(node)) { continue; }
            auto path = folder(node, *session);
            if (const auto* bad = std::get_if<Diagnostic>(&path)) { return *bad; }
            const auto& text = std::get<std::string>(path);
            auto& entries = scanned[node.id];
            entries.root = fs::path(std::u8string(text.begin(), text.end())).lexically_normal();
            auto paths = image_directory_files(entries.root);
            if (const auto* bad = std::get_if<Diagnostic>(&paths)) { return *bad; }
            for (const auto& file : std::get<std::vector<fs::path>>(paths)) {
                entries.members.emplace(file, local_image_version(file));
            }
        }
        return scanned;
    }
};

ImageDirectoryTrigger::ImageDirectoryTrigger(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ImageDirectoryTrigger::~ImageDirectoryTrigger() = default;
bool ImageDirectoryTrigger::configured(const Workflow& flow) { return std::ranges::any_of(flow.nodes, watches); }
const std::shared_ptr<TriggerControl>& ImageDirectoryTrigger::control() const { return impl_->source; }

Result<std::shared_ptr<ImageDirectoryTrigger>> ImageDirectoryTrigger::open(std::shared_ptr<WorkflowSession> session, WorkflowId workflow)
{
    const auto snapshot = session ? session->inspect().active : std::nullopt;
    const auto* flow = snapshot ? find_workflow(snapshot->solution(), workflow) : nullptr;
    if (!flow || !configured(*flow)) { return issue(ErrorCode::InvalidRunRequest, "No directory trigger is configured in this workflow."); }
    if (flow->trigger) { return issue(ErrorCode::InvalidRunRequest, "订阅目录与现有流程触发源冲突。"); }
    auto armed = TriggerControl::start_local(session, snapshot->identity(), workflow);
    if (const auto* bad = std::get_if<Diagnostic>(&armed)) { return *bad; }
    auto impl = std::unique_ptr<Impl>(new Impl{session, *snapshot, workflow, std::get<std::shared_ptr<TriggerControl>>(armed), {}, {}, 0, {}});
    auto before = impl->scan();
    if (const auto* bad = std::get_if<Diagnostic>(&before)) { return *bad; }
    impl->baseline = std::get<Directories>(std::move(before));
    impl->pending = impl->baseline;
    return std::shared_ptr<ImageDirectoryTrigger>(new ImageDirectoryTrigger(std::move(impl)));
}

Result<std::optional<TriggerReceipt>> ImageDirectoryTrigger::poll()
{
    const std::lock_guard lock(impl_->mutex);
    if (!impl_->source->accepting()) { return std::optional<TriggerReceipt>{}; }
    const auto current = impl_->session->inspect().active;
    if (!current || !current->same_capture(impl_->snapshot)) {
        impl_->source->disarm();
        return issue(ErrorCode::ResultIdentityMismatch, "Directory subscription belongs to a previous configuration. Arm the current configuration.");
    }
    auto scanned = impl_->scan();
    if (const auto* bad = std::get_if<Diagnostic>(&scanned)) { return *bad; }
    auto& observed = std::get<Directories>(scanned);
    auto& baseline = impl_->baseline;
    auto& ready = impl_->ready;
    auto& waiting = impl_->waiting;
    // A disappearing file is a deletion, an inaccessible directory is not.
    // A new directory starts at its own baseline; old queued events cannot follow it.
    std::erase_if(ready, [&](const Ready& event) {
        const auto& [node, file] = event.member;
        return !observed.at(node).contains(file, event.version);
    });
    std::erase_if(waiting, [&](const auto& item) {
        return !observed.at(item.first.first).members.contains(item.first.second);
    });
    std::vector<Member> deleted;
    std::optional<Diagnostic> warning;
    bool overflow = false;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& definition : find_workflow(impl_->snapshot.solution(), impl_->workflow)->nodes) {
        const auto node = definition.id;
        if (!observed.contains(node)) { continue; }
        const auto& listing = observed.at(node);
        const auto& last = impl_->pending.at(node);
        auto& confirmed = baseline.at(node);
        if (listing.root != confirmed.root) { confirmed = listing; continue; }
        for (const auto& [file, version] : confirmed.members) {
            if (!listing.members.contains(file) && !last.members.contains(file)) { deleted.emplace_back(node, file); }
        }
        for (const auto& [file, version] : listing.members) {
            if (confirmed.contains(file, version)) { continue; }
            const Member member{node, file};
            if (std::ranges::find(ready, member, &Ready::member) != ready.end()) { continue; }
            if (ready.size() >= max_pending) { overflow = true; break; }
            if (!last.contains(file, version) || !version || !version->size
                || !std::ifstream(detail::windows_access_path(file), std::ios::binary)) {
                auto& start = waiting.try_emplace(member, now).first->second;
                if (start <= now - write_budget && !warning) {
                    start = std::chrono::steady_clock::time_point::max();
                    const auto name = file.generic_u8string();
                    warning = issue(ErrorCode::InputUnavailable, "图片尚未写完或无法读取：" + std::string(name.begin(), name.end()));
                }
                continue;
            }
            waiting.erase(member);
            ready.push_back({member, *version});
        }
    }
    impl_->pending = std::move(observed);
    if (!overflow) { impl_->overflow_reported = false; }
    else if (!impl_->overflow_reported) {
        impl_->overflow_reported = true;
        return issue(ErrorCode::InputUnavailable, "目录变化积压，正在按序处理，空出位置后会继续扫描。");
    }
    if (warning) { return *warning; }
    if (ready.empty() && deleted.empty()) { return std::optional<TriggerReceipt>{}; }
    std::vector<DirectoryChange> changes;
    for (const auto& [node, listing] : baseline) {
        DirectoryChange change{node, {}};
        if (!ready.empty() && ready.front().member.first == node) {
            const auto& file = ready.front().member.second;
            if (local_image_version(file) != ready.front().version) {
                ready.pop_front();
                return std::optional<TriggerReceipt>{};
            }
            const auto name = file.generic_u8string();
            change.changed_files.emplace_back(name.begin(), name.end());
            change.version = ready.front().version;
        }
        changes.push_back(std::move(change));
    }
    auto receipt = impl_->source->directory_changed(++impl_->batch, std::move(changes));
    if (std::holds_alternative<RunHandle>(receipt.submission)) {
        for (const auto& [node, file] : deleted) { baseline.at(node).members.erase(file); }
        if (!ready.empty()) {
            const auto& [node, file] = ready.front().member;
            baseline.at(node).members[file] = ready.front().version;
            ready.pop_front();
        }
    } else if (std::holds_alternative<RunRejected>(receipt.submission)) {
        impl_->source->disarm();
    }
    return std::optional{std::move(receipt)};
}
} // namespace visionpro::infrastructure
