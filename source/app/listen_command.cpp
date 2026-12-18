#include "listen_command.hpp"
#include "run_summary.hpp"

#include <visionpro/infrastructure/communication_automation.hpp>

#include <algorithm>
#include <iostream>
#include <thread>

namespace visionpro::app {

int listen_for_events(const std::shared_ptr<workflow::WorkflowSession>& session,
    std::shared_ptr<infrastructure::SolutionDevices> devices, infrastructure::SolutionDocument active,
    workflow::ConfigSnapshot capture, const core::ToolRegistry& registry, std::chrono::milliseconds duration)
{
    using namespace core;
    using namespace infrastructure;
    using namespace workflow;
    using nlohmann::json;
    std::vector<Diagnostic> failures;
    std::string_view stage;
    const auto fail = [&](std::string_view operation, const Diagnostic& error) {
        if (failures.empty()) { stage = operation; }
        failures.push_back(error);
    };
    std::shared_ptr<CommunicationAutomation> listener;
    const auto start_listener = [&] {
        auto armed = CommunicationAutomation::start(session, devices, capture);
        if (const auto* error = std::get_if<Diagnostic>(&armed)) { fail("listen", *error); }
        else { listener = std::get<std::shared_ptr<CommunicationAutomation>>(std::move(armed)); }
    };
    std::uint64_t received{}, matches{}, runs{}, replies{};
    const auto finish_listener = [&] {
        if (!listener) { return; }
        listener->request_stop();
        const auto stats = listener->status();
        received += stats.received;
        matches += stats.matches;
        runs += stats.accepted;
        replies += stats.replies;
        listener.reset();
    };
    const auto flush_archive = [&] {
        auto flushed = active.flush_image_archive();
        if (const auto* error = std::get_if<Diagnostic>(&flushed)) { fail("image_archive", *error); }
    };

    start_listener();
    auto switches = json::array();
    std::optional<std::string> failed_path;
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (listener && std::chrono::steady_clock::now() < deadline) {
        auto request = listener->take_solution_switch();
        if (!request) { std::this_thread::sleep_for(std::chrono::milliseconds{10}); continue; }
        const std::u8string target(request->path.begin(), request->path.end());
        auto candidate = load_communication_switch(active.directory(), target, registry, active.resource_roots());
        if (!request->current()) { continue; }
        const auto reject = [&](const Diagnostic& error) {
            switches.push_back({{"path", request->path}, {"installed", false}, {"error", error.message}});
        };
        if (const auto* error = std::get_if<Diagnostic>(&candidate)) { reject(*error); continue; }

        auto next_devices = std::make_shared<SolutionDevices>();
        auto& doc = std::get<SolutionDocument>(candidate);
        auto next = activate_solution(*session, doc, next_devices);
        if (const auto* error = std::get_if<Diagnostic>(&next)) {
            // Reopening the same solution ID also retires the old capture. A failure
            // releasing or installing devices occurs after that replacement.
            const auto current = session->inspect();
            if (current.status == WorkflowSessionStatus::Active && current.active && current.active->same_capture(capture)) {
                reject(*error);
                continue;
            }
            fail("listen_switch", *error);
        }
        finish_listener();
        flush_archive();
        active = std::move(doc);
        devices = std::move(next_devices);
        if (failures.empty()) {
            capture = std::get<ConfigSnapshot>(std::move(next));
            if (std::ranges::any_of(active.solution().communication_events, &CommunicationEventRule::enabled)) {
                start_listener();
            }
        }
        if (!failures.empty()) { failed_path = request->path; break; }
        switches.push_back({{"path", request->path}, {"installed", true}});
    }
    finish_listener();
    auto closed = session->close();
    if (const auto* error = std::get_if<Diagnostic>(&closed)) { fail("close", *error); }
    flush_archive();
    if (!failures.empty()) {
        json report{{"stage", stage}, {"diagnostics", diagnostics_json(failures)}};
        if (failed_path) {
            report["solution"] = active.solution().id.to_string();
            report["path"] = *failed_path;
        }
        std::cerr << report.dump(2) << '\n';
        return 1;
    }
    std::cout << json{{"solution", active.solution().id.to_string()}, {"received", received}, {"matches", matches},
        {"accepted", runs}, {"replies", replies}, {"switches", std::move(switches)}}.dump(2) << '\n';
    return 0;
}
} // namespace visionpro::app
