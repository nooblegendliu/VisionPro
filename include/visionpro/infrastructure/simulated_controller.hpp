#pragma once
#include <visionpro/core/value.hpp>
#include <visionpro/core/id.hpp>
#include <chrono>
#include <deque>
#include <mutex>
#include <span>

namespace visionpro::workflow { struct Solution; }
namespace visionpro::infrastructure {
enum class ControllerLight { None, Brightness, State, Timed };
struct ControllerModel {
    std::string_view name;
    bool settings, inputs, outputs, polarity, output_interval;
    unsigned lights;
    ControllerLight light;
    bool output_details_unconfirmed{};
};
std::span<const ControllerModel> controller_models();
const ControllerModel* controller_model(std::string_view name);
inline std::string controller_node_key(core::WorkflowId workflow,core::NodeId node)
{ return workflow.to_string()+"/"+node.to_string(); }
enum class OutputCondition { Manual, Ok, Ng };
struct ControllerChannel {
    OutputCondition condition{OutputCondition::Manual};
    bool active_high{true}, falling_light_edge{}, light_normally_on{};
    unsigned delay_ms{}, duration_ms{50}, interval_ms{}, brightness{}, light_duration_ms{50};
    std::string source_node;
    bool operator==(const ControllerChannel&) const = default;
};
struct ControllerSettings {
    std::string model;
    unsigned input_count{4}, output_count{4};
    bool pnp{};
    bool poll{true};
    unsigned poll_us{1000};
    std::vector<ControllerChannel> channels=std::vector<ControllerChannel>(4);
    std::optional<unsigned> legacy_light_count;
    bool operator==(const ControllerSettings&) const = default;
};
std::vector<std::string> controller_issues(const ControllerSettings&, const workflow::Solution* = nullptr);
core::Result<core::ConfigValue> controller_config(const ControllerSettings&);
core::Result<ControllerSettings> controller_settings(const core::ConfigValue&);
struct ControllerTransition {
    std::chrono::steady_clock::time_point time;
    unsigned channel;
    bool light;
    unsigned value;
};
class SimulatedController {
public:
    explicit SimulatedController(ControllerSettings settings);
    void connect();
    void disconnect();
    bool ingest_output(std::span<const std::uint8_t> values);
    bool set_input(unsigned channel,bool high);
    std::optional<std::vector<std::uint8_t>> input_levels() const;
    bool set_light_trigger(unsigned channel,bool high);
    std::vector<unsigned> light_levels();
    void inspection_result(bool ok,std::string_view node = {});
    std::optional<std::vector<std::uint8_t>> next_input();
    std::vector<ControllerTransition> transitions();
    const ControllerSettings& settings() const { return settings_; }
private:
    using Clock=std::chrono::steady_clock;
    void advance(Clock::time_point now);
    void pulse(unsigned index,Clock::time_point now);
    void light_edge(unsigned index,bool high);
    ControllerSettings settings_;
    mutable std::mutex mutex_;
    bool online_{};
    Clock::time_point next_poll_{};
    std::vector<std::uint8_t> inputs_,sample_;
    std::vector<std::uint8_t> light_triggers_;
    std::vector<unsigned> light_levels_;
    std::vector<Clock::time_point> available_;
    std::deque<ControllerTransition> pending_,history_;
};
}
