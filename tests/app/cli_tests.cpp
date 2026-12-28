#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/trigger_control.hpp>
#include "production_tool_catalog.hpp"

#include <nlohmann/json.hpp>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace {
using namespace visionpro::core;
using namespace visionpro::infrastructure;
using namespace visionpro::workflow;
using Json = nlohmann::json;
namespace fs = std::filesystem;

int checks = 0;

void check(bool passed, std::string_view message)
{
    ++checks;
    if (!passed) { throw std::runtime_error(std::string(message)); }
}

template<class T> T take(Result<T> value)
{
    if (const auto* failure = std::get_if<Diagnostic>(&value)) {
        throw std::runtime_error(std::string(error_code_name(failure->code)) + ": " + failure->message);
    }
    return std::get<T>(std::move(value));
}

template<SchemaIdentity T> T key(std::string_view value) { return take(SchemaIdFactory::parse<T>(value)); }

std::string read_file(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) { throw std::runtime_error("Could not open a fixture file for reading."); }
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_file(const fs::path& path, std::string_view bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.close();
    if (!output) { throw std::runtime_error("Could not write a fixture file."); }
}

class ScratchDirectory final {
public:
    ScratchDirectory() : path(fs::current_path() / ("camera-cli-" + take(IdFactory::generate<MessageId>()).to_string()))
    {
        if (!fs::create_directory(path)) { throw std::runtime_error("Could not reserve the CLI fixture directory."); }
    }
    ~ScratchDirectory()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    ScratchDirectory(const ScratchDirectory&) = delete;
    ScratchDirectory& operator=(const ScratchDirectory&) = delete;

    const fs::path path;
};

class Handle final {
public:
    explicit Handle(HANDLE handle) : handle_(handle) {}
    ~Handle() { if (valid()) { CloseHandle(handle_); } }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    [[nodiscard]] bool valid() const { return handle_ && handle_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE get() const { return handle_; }

private:
    HANDLE handle_;
};

std::wstring quote_argument(std::wstring_view argument)
{
    std::wstring result(1, L'"');
    std::size_t slashes = 0;
    for (wchar_t character : argument) {
        if (character == L'\\') { ++slashes; continue; }
        result.append(character == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        result.push_back(character);
        slashes = 0;
    }
    result.append(2 * slashes, L'\\');
    result.push_back(L'"');
    return result;
}

struct CommandResult { DWORD exit_code; std::string output; std::string error; };

CommandResult invoke(const fs::path& executable, const fs::path& working, const std::vector<std::wstring>& arguments)
{
    const auto stdout_path = working / L"stdout.txt";
    const auto stderr_path = working / L"stderr.txt";
    auto command_line = quote_argument(executable.native());
    for (const auto& argument : arguments) { command_line += L" " + quote_argument(argument); }
    PROCESS_INFORMATION information{};
    {
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        const Handle output(CreateFileW(stdout_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable,
                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        const Handle error(CreateFileW(stderr_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        const Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!output.valid() || !error.valid() || !input.valid()) {
            throw std::runtime_error("Could not redirect the CLI test process.");
        }
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input.get();
        startup.hStdOutput = output.get();
        startup.hStdError = error.get();
        if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
            nullptr, working.c_str(), &startup, &information)) {
            throw std::runtime_error("Could not start the CLI test process (Win32 " + std::to_string(GetLastError()) + ").");
        }
    }
    const Handle process(information.hProcess);
    const Handle thread(information.hThread);
    if (WaitForSingleObject(process.get(), 10000) != WAIT_OBJECT_0) {
        TerminateProcess(process.get(), 1);
        WaitForSingleObject(process.get(), 1000);
        throw std::runtime_error("The CLI test process did not exit in time.");
    }
    DWORD exit_code = 0;
    if (!GetExitCodeProcess(process.get(), &exit_code)) { throw std::runtime_error("Could not read the CLI exit code."); }
    return {exit_code, read_file(stdout_path), read_file(stderr_path)};
}

Json success(const CommandResult& result)
{
    if (result.exit_code != 0) { throw std::runtime_error("CLI command failed: " + result.error + result.output); }
    check(result.error.empty(), "Successful commands leave stderr empty.");
    return Json::parse(result.output);
}

bool text_is(const Json& value, std::string_view expected)
{
    const auto* actual = value.get_ptr<const std::string*>();
    return actual && *actual == expected;
}

const Json& find_by(const Json& items, std::string_view field, std::string_view value)
{
    const auto found = std::ranges::find_if(items, [&](const Json& item) { return text_is(item.at(field), value); });
    if (found == items.end()) { throw std::runtime_error("The report is missing " + std::string(value) + '.'); }
    return *found;
}

const Json& produced(const Json& call, std::string_view name = "value")
{
    const auto& result = find_by(call.at("outputs"), "id", name);
    check(result.at("status") == "Produced", "The expected output was produced.");
    return result.at("value");
}

void rejected(const CommandResult& result, DWORD exit_code, std::string_view code)
{
    if (result.exit_code != exit_code) { throw std::runtime_error("Unexpected CLI exit: " + result.error + result.output); }
    const auto report = Json::parse(result.error);
    check(report.at("stage").is_string() && !report.at("stage").get_ref<const std::string&>().empty(), "Errors identify the failing stage.");
    check(std::ranges::any_of(report.at("diagnostics"), [&](const Json& item) { return text_is(item.at("code"), code); }),
        "Errors preserve the diagnostic code.");
}

std::vector<FrameGrabberCamera> grabber_cards()
{
    const auto id = [] { return take(IdFactory::generate<FrameGrabberCameraId>()); };
    // References deliberately do not resolve: no driver or vendor file is needed for execution.
    return {
        {id(), 12, "HKR", 0, ResourcePath{PathBase::SolutionDirectory, "未安装/line.hcf", {}}, HkrConfig{}},
        {id(), 14, "Dalsa", 1, ResourcePath{PathBase::SolutionDirectory, "未安装/area.ccf", {}}, DalsaConfig{4}},
        {id(), 16, "Matrox", 2, {}, MatroxConfig{}}
    };
}

void run_external_image(const fs::path& executable, const fs::path& working, const fs::path& manifest)
{
    const auto supplied = success(invoke(executable, working, {L"run", L"--solution", manifest.native(),
        L"--workflow", L"5ca4f87a-ea1e-4d62-89b0-000000061020", L"--input", L"frame=1",
        L"--input", LR"(image={"format":"Mono8","width":1,"height":2,"stride":2,"coordinates":"camera","pixels":"04ff08"})"}));
    const auto& pixels = produced(supplied.at("nodes").front(), "image");
    check(supplied.at("quiescent") == true && supplied.at("call_order").size() == 1 &&
        pixels.at("samples").at("minimum") == 4 && pixels.at("samples").at("maximum") == 8,
        "CLI public Image inputs preserve declared row strides and exclude padding from samples.");
}

void cards_only(const fs::path& executable, const fs::path& working, const ToolRegistry& registry, Solution draft)
{
    // Retain only the public image input workflow. It has no trigger or resource binding.
    draft.workflows.erase(draft.workflows.begin());
    draft.layouts.clear();
    draft.resources.clear();
    draft.frame_grabber_cameras = grabber_cards();
    const auto directory = working / "cards_only";
    const auto manifest = directory / solution_manifest_name;
    take(write_new_solution(directory, draft));
    const auto reload = [&](const Solution& expected) {
        const auto disk = Json::parse(read_file(manifest));
        check(!disk.contains("device_format_version") && disk.at("resources").empty() &&
            disk.at("frame_grabber_cameras").at("items").size() == 3,
            "Offline cards created a device format marker or endpoint.");
        auto document = take(load_solution(directory, registry));
        const auto& saved = document.solution();
        check(document.can_save() && !document.offline_device_draft() && !has_solution_devices(saved) &&
            saved.resources.empty() && take(camera_id_catalog(saved)).empty() &&
            saved.frame_grabber_cameras == expected.frame_grabber_cameras,
            "Cards migrated, became cameras or changed after loading.");
        const auto execution = take(open_solution_execution(document, registry));
        const auto& active = execution.snapshot.solution();
        check(active.frame_grabber_cameras.empty() && active.resources.empty() && active.camera_trigger_routes.empty() &&
            active.workflows.size() == 1 && !active.workflows.front().trigger && active.workflows.front().nodes.front().resources.empty(),
            "Editor-only cards entered the execution snapshot or acquired a hardware dependency.");
        return document;
    };
    const auto loaded = reload(draft);
    auto edited = loaded.solution();
    std::get<DalsaConfig>(edited.frame_grabber_cameras.at(1).config).buffer_count = 8;
    take(save_solution(loaded, edited));
    const auto saved = reload(edited);
    const auto before = read_file(manifest);
    run_external_image(executable, working, manifest);
    check(saved.matches_manifest(before) && read_file(manifest) == before,
        "CLI execution must not rewrite the card-only solution.");
}

void mixed_camera_and_cards(const ToolRegistry& registry, const SolutionDocument& document)
{
    const auto& source = document.solution();
    const auto& camera = source.resources.at(0);
    const auto& binding = source.workflows.at(0).nodes.at(0).resources.at(0);
    const auto numbers = take(camera_id_catalog(source));
    check(numbers.size() == 1 && camera.camera_id && binding.resource.id == camera.id &&
        std::get<DeviceResource>(camera.location).adapter.text() == "visionpro.camera.simulated",
        "Isolation fixture requires exactly one bound simulated camera.");

    std::stop_source lifetime;
    const auto devices = std::make_shared<SolutionDevices>(lifetime.get_token());
    const auto setup = take(devices->begin_camera_setup(camera, document.directory(), 1));
    take(devices->commit_camera_setup(setup, 1));
    auto session = take(WorkflowSession::create(registry));
    auto active = take(activate_solution(*session, document, devices));
    const auto access = take(devices->camera_debug(camera));
    const auto generation = devices->status(camera).camera_generation;
    const auto sim = simulated_camera();
    // Bound the card edits by two explicit operations on the original simulated
    // global camera. An extra successful capture in any mode advances its sequence.
    const auto sequence = [&] {
        const auto sample = take(access->next(CameraMode::Single, std::chrono::seconds(2), false, {}));
        check(!sample.passive && sample.frame && sample.frame->image.frame,
            "Unexpected passive frame or loss of the simulated camera.");
        return sample.frame->image.frame->sequence;
    };
    const auto first_frame = sequence();
    const auto before = sim->connection_counts();
    const auto output = devices->output_status();
    check(generation != 0 && sim->connected() && access->same_connection(), "Missing confirmed camera connection.");

    auto draft = source;
    const auto apply_cards = [&] {
        take(validate_frame_grabber_cameras(draft));
        const auto batch = take(devices->prepare_camera_setups({}, draft.resources, 1));
        batch->commit();
        take(batch->cleanup());
        take(devices->reconcile_camera_setups(draft.resources, 1, document.directory()));
        auto execution = draft;
        take(derive_camera_triggers(execution, registry));
        const auto provider = take(FileResourceProvider::create(execution, document.directory(), {}, {}, devices));
        active = take(session->publish(active, execution, provider));
        const auto& running = active.solution();
        check(take(camera_id_catalog(draft)) == numbers && take(camera_id_catalog(running)) == numbers &&
            running.frame_grabber_cameras.empty() && running.resources.size() == 1 &&
            running.resources.front().id == camera.id && running.resources.front().location == camera.location,
            "Card edits changed the camera catalog or reached production resources.");
        const auto& bound = running.workflows.at(0).nodes.at(0).resources.at(0);
        const auto& delivered = running.workflows.at(1).trigger;
        check(bound.slot == binding.slot && bound.resource == binding.resource &&
            delivered && delivered->camera && delivered->camera->device == camera.id &&
            running.camera_trigger_routes.size() == 1 && running.camera_trigger_routes.front().camera == camera.id,
            "Card edits changed an acquisition binding, delivered trigger or camera route.");
        auto lease = take(devices->camera(camera, active.identity()));
        check(lease->serial() == "SIM-001", "Published access no longer points at the original camera.");
        take(lease->finish());
        const auto status = devices->status(camera);
        const auto after = sim->connection_counts();
        const auto notifications = devices->output_status();
        check(status.phase == DevicePhase::Connected && status.camera_generation == generation && access->same_connection() &&
            before.opens == after.opens && before.closes == after.closes && before.applications == after.applications &&
            before.loads == after.loads && before.saves == after.saves && before.writes == after.writes &&
            before.software_triggers == after.software_triggers && before.discarded_software_frames == after.discarded_software_frames &&
            before.output_commands == after.output_commands && notifications.sent == output.sent &&
            notifications.failed == output.failed && notifications.skipped == output.skipped,
            "Card edits replaced the camera, accessed hardware controls or emitted notifications.");
    };
    draft.frame_grabber_cameras = grabber_cards();
    // A global camera between card entries keeps its own resource ID and display number.
    ++draft.frame_grabber_cameras[1].order;
    ++draft.frame_grabber_cameras[2].order;
    apply_cards();
    draft.frame_grabber_cameras.clear();
    apply_cards();
    check(sequence() == first_frame + 1, "Card edits consumed an extra global camera frame.");
    take(session->close());
    devices->close();
}

void cameras(const fs::path& executable)
{
    ScratchDirectory scratch;
    const auto package = scratch.path / "camera";
    fs::copy(VISIONPRO_CAMERA_DIRECTORY, package, fs::copy_options::recursive);
    const auto manifest = package / "solution.json";
    const auto sample = Json::parse(read_file(manifest));
    // The published sample now uses the unified source. Reconstruct both legacy
    // tool configurations on the copy, including the old subgraph's host needs.
    auto original = sample;
    for (std::size_t i = 0; i < 2; ++i) {
        auto& node = original.at("workflows").at(i).at("nodes").at(0);
        node.at("configuration").at("type") = i == 0 ? "visionpro.camera.acquire" : "visionpro.camera.frame";
        auto& bindings = node.at("bindings");
        const auto removed = std::remove_if(bindings.begin(), bindings.end(), [](const Json& binding) {
            const auto& id = binding.at("target").at("id");
            return id == "source_type" || id == "camera_input" || id == "decode_mode";
        });
        bindings.erase(removed, bindings.end());
    }
    const auto legacy = original.dump();
    auto soft = original;
    auto& settings = soft.at("resources").at(0).at("location").at("configuration").at("value");
    const auto mode = std::ranges::find_if(settings, [](const Json& field) { return field.at("id") == "mode"; });
    check(mode != settings.end(), "Missing acquisition mode.");
    mode->at("value").at("value") = "Software";
    write_file(manifest, soft.dump());
    const auto single = success(invoke(executable, scratch.path, {L"run", L"--solution", manifest.native(),
        L"--workflow", L"5ca4f87a-ea1e-4d62-89b0-000000061010"}));
    const auto& call = single.at("nodes").at(0);
    check(single.at("quiescent") == true && produced(call, "frame_number") == "1" && produced(call, "serial") == "SIM-001"
        && produced(call, "image").at("samples").at("minimum") == 7, "Single capture returned the first simulated frame.");
    write_file(manifest, legacy);
    rejected(invoke(executable, scratch.path, {L"run", L"--solution", manifest.native(),
        L"--workflow", L"5ca4f87a-ea1e-4d62-89b0-000000061010"}), 1, "MissingRequiredValue");
    const auto stream = success(invoke(executable, scratch.path, {L"trigger", L"--solution", manifest.native(),
        L"--workflow", L"5ca4f87a-ea1e-4d62-89b0-000000061020", L"--camera-frames", L"2"}));
    const auto& stats = stream.at("camera");
    check(stats.at("received") == 2 && stats.at("accepted") == 2 && stats.at("rejected") == 0
        && stats.at("missing") == 0 && stats.at("duplicates") == 0 && stats.at("closed") == true
        && stream.at("quiescent") == true, "Two frames drained without loss and the device closed.");
    const auto& events = stream.at("events");
    check(events.size() == 2 && events[0].at("correlation") != events[1].at("correlation"), "One workpiece key per frame.");
    for (int i = 0; i < 2; ++i) {
        const auto& event = events.at(i);
        const auto& result = event.at("result");
        const auto& image = produced(result.at("nodes").at(0), "image");
        const auto sequence = std::to_string(i + 1);
        const int sample = i ? 31 : 7;
        check(result.at("call_order").size() == 1 && event.at("frame") == sequence && event.at("camera").at("device_frame_number") == sequence
            && image.at("frame").at("sequence") == sequence && image.at("samples").at("minimum") == sample
            && image.at("samples").at("maximum") == sample, "A hardware event submitted its own retained pixels exactly once.");
    }
    rejected(invoke(executable, scratch.path, {L"trigger", L"--solution", manifest.native(),
        L"--workflow", L"5ca4f87a-ea1e-4d62-89b0-000000061020", L"--frame", L"1"}), 1, "InvalidRunRequest");
    check(read_file(manifest) == legacy, "Reading and executing a legacy camera solution must never write its manifest.");
    const auto registry = take(visionpro::app::make_production_tool_registry());
    const auto loaded = take(load_solution(package, registry));
    // The requested workflow selects one physical camera. Priority follows the solution's workflow order.
    {
        auto fixture = sample;
        auto second = fixture.at("workflows").at(1);
        const std::string first_id = second.at("id"), old_node = second.at("nodes").at(0).at("id");
        const std::string second_id = "5ca4f87a-ea1e-4d62-89b0-000000061030", node_id = "5ca4f87a-ea1e-4d62-89b0-000000061031";
        const auto remap = [&](auto&& self, Json& value) -> void {
            if (value.is_string()) {
                if (value == first_id) { value = second_id; } else if (value == old_node) { value = node_id; }
            } else if (value.is_structured()) { for (auto& child : value) { self(self, child); } }
        };
        remap(remap, second);
        second["name"] = "Routed camera B";
        second["trigger"]["source"] = "test.camera.b";
        fixture["workflows"].push_back(second);
        const auto directory = scratch.path / "routed_camera";
        fs::create_directory(directory);
        const auto file = directory / "solution.json";
        const auto run = [&] {
            return invoke(executable, scratch.path, {L"trigger", L"--solution", file.native(),
                L"--workflow", L"5ca4f87a-ea1e-4d62-89b0-000000061020", L"--camera-frames", L"1"});
        };
        write_file(file, fixture.dump());
        const auto before = success(run());
        const std::string direct = fixture.at("workflows").at(0).at("id");
        const std::vector expected{direct, first_id, second_id};
        check(before.at("camera").at("candidate_order") == expected &&
            before.at("events").front().at("workflow") == direct && read_file(file) == fixture.dump(),
            "Direct acquisition and delivered camera entries did not share the derived route.");
        for (const auto& order : {std::vector{second_id,first_id}, std::vector{first_id,second_id}}) {
            fixture["camera_trigger_routes"] = Json::array({{{"camera",second.at("trigger").at("camera").at("device")},{"workflows",order}}});
            write_file(file, fixture.dump());
            const auto armed = success(run());
            const auto& event = armed.at("events").front();
            check(armed.at("events").size() == 1 && armed.at("camera").at("candidate_order") == expected &&
                armed.at("camera").at("accepted") == 1 && armed.at("camera").at("all_busy_not_inspected") == 0 &&
                event.at("workflow") == direct && event.at("source") == "camera." + direct &&
                event.at("camera").at("device_frame_number") == "1" && event.at("admission") == "immediate" &&
                read_file(file) == fixture.dump(), "CLI priority changed with the legacy route or the selected source lost its frame identity.");
        }
    }
    {
        auto sdk = loaded.solution();
        auto& flow = sdk.workflows.at(1);
        flow.trigger.reset();
        flow.interface.outputs.clear();
        flow.outputs.clear();
        auto& bindings = flow.nodes.front().bindings;
        auto kind = std::ranges::find(bindings, BindingTarget{key<ParameterId>("source_type")}, &Binding::target);
        auto& selected = std::get<ConfigValue>(kind->sources.front());
        selected = take(ConfigValue::enumeration(selected.type(), key<EnumMemberId>("SDK")));
        const auto sdk_package = scratch.path / "sdk";
        take(write_new_solution(sdk_package, sdk));
        run_external_image(executable, scratch.path, sdk_package / solution_manifest_name);
        cards_only(executable, scratch.path, registry, std::move(sdk));
        mixed_camera_and_cards(registry, loaded);
    }
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& flow = loaded.solution().workflows.at(i);
        const auto& node = flow.nodes.front();
        const auto& before = original.at("workflows").at(i).at("nodes").at(0);
        check(std::get<ToolConfiguration>(node.configuration).type.text() == "visionpro.image.source"
            && text_is(before.at("id"), node.id.to_string()), "Migration preserves both original camera node IDs.");
        const auto selection = std::ranges::find(node.bindings, BindingTarget{key<ParameterId>("camera_input")}, &Binding::target);
        check(selection != node.bindings.end() && std::get<ConfigValue>(selection->sources.front()).as_enum()->text()
                == (i == 0 ? "Acquire" : "Delivered"), "A triggered frame must stay delivered rather than being acquired again.");
    }
    const auto old_package = scratch.path / "subgraph";
    take(export_subgraph_package(old_package, loaded.solution(), loaded.solution().workflows.front().id, {}, registry, &loaded));
    const auto sub_manifest = old_package / subgraph_manifest_name;
    auto disk_package = Json::parse(read_file(sub_manifest));
    disk_package["model"]["workflows"][0]["nodes"] = original.at("workflows").at(0).at("nodes");
    disk_package["host"]["node_state"] = false;
    write_file(sub_manifest, disk_package.dump());
    const auto imported = take(import_subgraph_package(old_package, loaded.solution(), {}, {}, registry, &loaded));
    const auto* added = find_workflow(imported.solution, imported.workflow);
    check(added && std::get<ToolConfiguration>(added->nodes.front().configuration).type.text() == "visionpro.image.source"
        && added->nodes.front().resources.front().resource.id == loaded.solution().resources.front().id,
        "A legacy subgraph derives the new state requirement and retains its host camera binding.");
    const auto denied = import_subgraph_package(old_package, loaded.solution(), {}, {}, registry, &loaded, {false, true, true});
    check(std::get<Diagnostic>(denied).code == ErrorCode::MissingCapability, "An upgraded package still requires host node state.");
    auto future = original;
    future["workflows"][0]["nodes"][0]["configuration"]["future_field"] = true;
    write_file(manifest, future.dump());
    const auto unsupported = take(load_solution(package, registry));
    check(!unsupported.can_save() && std::holds_alternative<Diagnostic>(save_solution(unsupported, unsupported.solution()))
        && read_file(manifest) == future.dump(), "Unknown future fields survive failed migration/save attempts on disk.");
    write_file(manifest, legacy);
    success(invoke(executable, scratch.path, {L"save", L"--solution", manifest.native()}));
    auto absent = Json::parse(read_file(manifest));
    check(absent.at("workflows").at(0).at("nodes").at(0).at("configuration").at("type") == "visionpro.image.source"
        && absent.at("workflows").at(1).at("trigger") == original.at("workflows").at(1).at("trigger"),
        "Explicit save writes the unified node and preserves the original trigger declaration.");
    auto& fields = absent.at("resources").at(0).at("location").at("configuration").at("value");
    const auto serial = std::ranges::find_if(fields, [](const Json& field) { return field.at("id") == "serial"; });
    check(serial != fields.end() && serial->at("value").at("value") == "SIM-001", "Missing simulated camera serial.");
    serial->at("value").at("value") = "unavailable";
    for (auto& field : fields) {
        if (field.at("id") == "mode") { field.at("value").at("value") = "Software"; }
    }
    write_file(manifest, absent.dump());
    rejected(invoke(executable, scratch.path, {L"run", L"--solution", manifest.native(),
        L"--workflow", L"5ca4f87a-ea1e-4d62-89b0-000000061010"}), 1, "ResourceNotFound");
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        if (argc != 2) { throw std::runtime_error("Expected the CLI executable path."); }
        cameras(fs::absolute(argv[1]));
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
