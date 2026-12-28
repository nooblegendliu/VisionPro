#include <visionpro/infrastructure/mvs_camera.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include "mvs_reservations.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <fstream>
#include <iostream>
#include <cmath>

namespace {
using namespace visionpro::core;
using namespace visionpro::infrastructure;

bool reservation_conflicts()
{
    using mvs_detail::CameraClaim;
    mvs_detail::CameraReservations registry;
    SimulatedCamera a, b; // Only distinct owner addresses are used. Neither device connects.
    const CameraClaim serial{"SN-42", "192.0.2.10", "192.0.2.12"};
    const CameraClaim ip{"", serial.local_ip, serial.camera_ip};
    const CameraClaim gentl{"SN-42", "", "", "producer.cti", "if-1", "dev-2"};
    if (!registry.reserve(&a, serial) || registry.reserve(&b, ip) || registry.reserve(&b, gentl)) { return false; }
    registry.release(&a);
    if (!registry.reserve(&b, ip) || !registry.reserve(&b, serial) || registry.reserve(&a, gentl)) { return false; }
    registry.release(&b);
    auto unresolved = gentl;
    unresolved.serial.clear();
    if (!registry.reserve(&a, serial) || !registry.reserve(&b, unresolved) || registry.reserve(&b, gentl)) { return false; }
    registry.release(&b);
    registry.release(&a);
    return registry.reserve(&b, gentl) && !registry.reserve(&a, unresolved) && !registry.reserve(&a, serial);
}

// Only explicit --setup-* requests can open hardware. Use current parameters,
// no user set, trigger, preview, acquisition or publication.
bool probe_setup(std::string serial, const CameraLocator& locator, std::optional<ErrorCode> expected = {})
{
    CameraBaseSettings base;
    base.setup.profile.locator = locator;
    auto config = camera_device_config(serial, 0, {}, CameraConnectionSettings{}, base);
    if (auto* d = std::get_if<Diagnostic>(&config)) { std::cerr << d->message << '\n'; return false; }
    const auto id = std::get<ResourceId>(IdFactory::generate<ResourceId>());
    ResourceDefinition resource{id, "MVS", ResourceKind::Device,
        DeviceResource{std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>("visionpro.camera.mvs")),
            std::get<ConfigValue>(std::move(config))}};
    SolutionDevices devices;
    for (int i = 0; i < (expected ? 2 : 1); ++i) {
        auto opened = devices.begin_camera_setup(resource, {}, 1);
        if (auto* d = std::get_if<Diagnostic>(&opened)) {
            if (expected && d->code == *expected && d->location.resource == id && !d->message.empty()) { continue; }
            std::cerr << error_code_name(d->code) << " " << d->message << '\n';
            return false;
        }
        auto session = std::get<std::shared_ptr<CameraSetupSession>>(opened);
        if (expected || !session->temporary() || !session->same_connection()) { return false; }
        const auto identity = session->identity();
        const auto settings = session->current_settings();
        const auto* camera = std::get_if<CameraIdentity>(&identity);
        const auto* parameters = std::get_if<CameraCurrentSettings>(&settings);
        if (!camera || camera->model.empty() || camera->serial.empty() || !parameters || !parameters->exposure_us ||
            !std::isfinite(*parameters->exposure_us) || *parameters->exposure_us <= 0) {
            std::cerr << "No valid model, serial or ExposureTime.\n";
            return false;
        }
        std::cout << camera->model << " serial " << camera->serial << " exposure " << *parameters->exposure_us << " us\n";
        auto closed = session->close();
        if (auto* d = std::get_if<Diagnostic>(&closed)) { std::cerr << d->message << '\n'; return false; }
        if (session->same_connection()) { return false; }
    }
    return true;
}

// The MVS factory validates the locator without initializing the SDK or opening hardware.
bool offline_locators()
{
    const auto rejected = [](std::string_view serial, const CameraLocator& locator, ErrorCode reason) {
        const auto result = open_mvs_camera(serial, locator);
        const auto* failure = std::get_if<Diagnostic>(&result);
        return failure && failure->code == reason;
    };
    const auto unopened = [](std::string_view serial, const CameraLocator& locator) {
        auto result = open_mvs_camera(serial, locator);
        const auto* device = std::get_if<std::shared_ptr<CameraDevice>>(&result);
        if (!device || (*device)->connected() || !(*device)->identity().serial.empty()) { return false; }
        (*device)->close();
        return std::holds_alternative<std::monostate>((*device)->finish());
    };
    CameraLocator ip;
    ip.method = CameraConnectionMethod::Ip;
    ip.local_ip = "192.0.2.10";
    ip.camera_ip = "198.51.100.7";
    if (!unopened("ip:198.51.100.7", ip) || !unopened("SN-42", ip) ||
        !rejected("ip:198.51.100.8", ip, ErrorCode::ResourceVersionMismatch) ||
        !rejected("ip:198.51.100.7", {}, ErrorCode::ResourceVersionMismatch)) { return false; }
    for (const auto* bad : {"", "0.0.0.0", "127.0.0.1", "224.0.0.1", "255.255.255.255", "192.0.2.10", "192.0.2.256"}) {
        ip.camera_ip = bad;
        if (!rejected("SN-42", ip, ErrorCode::InvalidResource)) { return false; }
    }
    ip.camera_ip = "127.0.0.1";
    if (!probe_setup("ip:127.0.0.1", ip, ErrorCode::InvalidResource)) { return false; }

    namespace fs = std::filesystem;
    const auto id = IdFactory::generate<ResourceId>();
    if (std::holds_alternative<Diagnostic>(id)) { return false; }
    const auto folder = fs::temp_directory_path() / std::get<ResourceId>(id).to_string();
    if (!fs::create_directory(folder)) { return false; }
    struct Cleanup {
        fs::path folder;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(folder / "producer.CTI", ec);
            fs::remove(folder, ec);
        }
    } cleanup{folder};
    // The empty file is only for canonical path resolution. Never load it into the SDK.
    if (!std::ofstream(folder / "producer.CTI").good()) { return false; }
    auto canonical = resolve_gentl_producer("producer.CTI", folder);
    if (!std::holds_alternative<std::string>(canonical) ||
        !std::holds_alternative<Diagnostic>(resolve_gentl_producer("producer.CTI", {}))) { return false; }
    CameraLocator gentl;
    gentl.method = CameraConnectionMethod::GenTL;
    gentl.interface_id = "if-1";
    gentl.device_id = "dev-2";
    gentl.cti_path = std::get<std::string>(canonical);
    if (!unopened("gentl:if-1/dev-2", gentl) || !unopened("SN-42", gentl) ||
        !rejected("gentl:if-1/dev-3", gentl, ErrorCode::ResourceVersionMismatch) ||
        !rejected("ip:198.51.100.7", gentl, ErrorCode::ResourceVersionMismatch)) { return false; }
    gentl.cti_path = (folder / "missing.cti").string();
    if (!probe_setup("gentl:if-1/dev-2", gentl, ErrorCode::ResourceNotFound)) { return false; }
    gentl.device_id.clear();
    return rejected("SN-42", gentl, ErrorCode::InvalidResource);
}
} // namespace

int main(int argc,char** argv)
{
    using namespace visionpro::core;
    using namespace visionpro::infrastructure;
    if (argc == 2 && std::string_view(argv[1]) == "--offline") {
        if (!reservation_conflicts() || !offline_locators()) { std::cerr << "MVS locator checks failed.\n"; return 1; }
        std::cout << "MVS offline locator checks passed.\n";
        return 0;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--setup-serial") {
        return probe_setup(argv[2], {}) ? 0 : 1;
    }
    if (argc == 4 && std::string_view(argv[1]) == "--setup-ip") {
        CameraLocator locator;
        locator.method = CameraConnectionMethod::Ip;
        locator.local_ip = argv[2];
        locator.camera_ip = argv[3];
        return probe_setup("ip:" + locator.camera_ip, locator) ? 0 : 1;
    }
    if (argc == 5 && std::string_view(argv[1]) == "--setup-cti") {
        CameraLocator locator;
        locator.method = CameraConnectionMethod::GenTL;
        locator.cti_path = argv[2];
        locator.interface_id = argv[3];
        locator.device_id = argv[4];
        return probe_setup("gentl:" + locator.interface_id + "/" + locator.device_id, locator) ? 0 : 1;
    }
    if(argc==3 && std::string_view(argv[1])=="--cti"){
        auto result=query_gentl_cameras(argv[2]);
        if(auto* e=std::get_if<Diagnostic>(&result)){std::cerr<<e->message;return 1;}
        const auto& inventory=std::get<MvsCameraInventory>(result);
        std::cout<<"GenTL interfaces "<<inventory.interfaces.size()<<", devices "<<inventory.devices.size()<<'\n';
        for(const auto& iface:inventory.interfaces)std::cout<<iface<<'\n';
        for (const auto& camera : inventory.devices) {
            std::cout << camera.interface_id << ' ' << camera.device_id << ' ' << camera.model << '\n';
        }
        return 0;
    }
    if (argc != 1) { std::cerr << "Invalid inventory test arguments.\n"; return 1; }
    const auto listed = query_mvs_cameras();
    if (const auto* failure = std::get_if<Diagnostic>(&listed)) {
        std::cerr << failure->message;
        if (failure->external) { std::cerr << " (0x" << std::hex << failure->external->raw_code << ")"; }
        return 1;
    }
    const auto& inventory = std::get<MvsCameraInventory>(listed);
    std::cout << "MVS SDK " << inventory.sdk_version << "; GigE/USB devices: " << inventory.devices.size() << '\n';
    for (const auto& camera : inventory.devices) {
        if (!camera.accessible.has_value() || (camera.transport == "GigE" &&
            (camera.local_ip.empty() || camera.camera_ip.empty() || camera.subnet_mask.empty()))) { return 1; }
        std::cout << camera.transport << ' ' << camera.model << " firmware " << camera.firmware << '\n';
    }
    // A serial longer than the SDK's serial-number fields can never open a real device.
    const std::string absent(300, 'x');
    if (!probe_setup(absent, {}, ErrorCode::ResourceNotFound)) { return 1; }
    auto opened = open_mvs_camera(absent);
    if (std::holds_alternative<Diagnostic>(opened)) { return 1; }
    const auto source = std::get<ResourceId>(IdFactory::parse<ResourceId>("00000000-0000-4000-8000-000000000001"));
    const auto frame = std::get<CoordinateSystemId>(SchemaIdFactory::parse<CoordinateSystemId>("camera"));
    auto device = std::get<std::shared_ptr<CameraDevice>>(opened);
    const auto result = device->capture({source, frame, CameraMode::Single, std::chrono::seconds(3)}, {});
    device->close();
    const auto* failure = std::get_if<Diagnostic>(&result);
    if (!failure || failure->code != ErrorCode::ResourceNotFound) { return 1; }
    std::cout << "Unlisted serial: " << error_code_name(failure->code) << '\n';
    if (std::holds_alternative<Diagnostic>(device->finish())) { return 1; }
    return 0;
}
