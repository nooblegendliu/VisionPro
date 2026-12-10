#pragma once
#include <filesystem>

#include <functional>
#include <visionpro/infrastructure/camera_profile.hpp>

#include <visionpro/core/camera_mode.hpp>
#include <visionpro/core/tool_execution.hpp>

#include <stop_token>

namespace visionpro::infrastructure {

enum class CameraControlMode { Current, Fixed, Once, Continuous };
struct CameraControlSetting {
    CameraControlMode mode{CameraControlMode::Current};
    std::optional<double> value{};
    bool operator==(const CameraControlSetting&) const = default;
};
struct CameraSetup {
    std::optional<int> width{}, height{};
    std::optional<std::string> pixel_format{};
    std::optional<double> frame_rate{}, trigger_delay_us{};
    int batch_size{1};
    std::chrono::milliseconds batch_wait{1000};
    bool load_user_set{};
    CameraProfile profile{};
    bool operator==(const CameraSetup&) const = default;
};
struct CameraBaseSettings {
    CameraControlSetting exposure{}, gain{};
    std::optional<std::string> trigger_line{};
    CameraSetup setup{};
    bool operator==(const CameraBaseSettings&) const = default;
};
struct CameraControlCapability {
    std::optional<double> minimum{}, maximum{};
    std::string unit;
    bool once{}, continuous{};
    bool operator==(const CameraControlCapability&) const = default;
};
struct CameraAxis { int minimum{}, maximum{}, increment{1}; bool operator==(const CameraAxis&) const = default; };
struct CameraCurrentSettings {
    std::optional<double> exposure_us{}, gain{}, frame_rate{}, delay_us{};
    std::optional<int> width{},height{};
    std::optional<std::string> pixel_format{};
};
enum class CameraStreamUse { Idle, Manual, Preview, Production };
struct CameraCapabilities {
    CameraControlCapability exposure, gain;
    std::vector<std::string> trigger_lines;
    bool independent_preview{}; // Explicitly verified on this backend.
    std::optional<CameraAxis> width{}, height{};
    std::vector<std::string> pixel_formats{};
    CameraControlCapability frame_rate{}, trigger_delay{};
    bool user_set_load{}, user_set_save{};
    std::vector<CameraFeature> features{};
    bool multicast{}, software_output{};
    CameraStreamUse stream_use{CameraStreamUse::Idle};
    CameraAccessRole role{CameraAccessRole::Exclusive};
    bool operator==(const CameraCapabilities&) const = default;
};

struct CameraCaptureControls {
    std::optional<double> exposure_us{};
    std::optional<double> gain{};
    bool operator==(const CameraCaptureControls&) const = default;
};

struct CameraCaptureRequest {
    core::ResourceId source;
    core::CoordinateSystemId coordinates;
    core::CameraMode mode;
    std::chrono::milliseconds timeout;
    CameraCaptureControls controls{};
    unsigned strobe_channels{};
};

struct CameraFrame {
    core::ImageFrame image;
    std::string timestamp_source;
    std::optional<std::uint64_t> device_ticks;
    std::optional<std::uint64_t> tick_frequency_hz;
    std::optional<double> device_duration{};
    core::TimingUnit device_duration_unit{core::TimingUnit::Unknown};
    std::optional<std::uint64_t> device_frame_number{};
    std::optional<std::uint64_t> lost_packets{};
    std::optional<std::uint64_t> lost_frames{};
    std::optional<std::uint64_t> acquire_failures{};
    // Only a backend with a verified strobe mapping supplies these in light-channel order.
    std::vector<core::ImageFrame> strobe_images{};
    std::uint64_t received_in_stream{};
    std::optional<double> actual_fps{};
};

class CameraDevice {
public:
    virtual ~CameraDevice() = default;
    [[nodiscard]] virtual core::Result<std::monostate> connect() = 0;
    [[nodiscard]] virtual bool connected() const = 0;
    [[nodiscard]] virtual CameraCapabilities capabilities() const { return {}; }
    [[nodiscard]] virtual core::Result<std::monostate> user_set(bool save);
    [[nodiscard]] virtual CameraCurrentSettings current_settings() const { return {}; }
    [[nodiscard]] virtual core::Result<std::monostate> apply_base(const CameraBaseSettings&) = 0;
    [[nodiscard]] virtual core::Result<std::monostate> start_stream(core::CameraMode);
    [[nodiscard]] virtual core::Result<std::monostate> pulse_output();
    [[nodiscard]] virtual bool acquiring() const { return false; }
    [[nodiscard]] virtual core::Result<std::monostate> stop_stream() { return std::monostate{}; }
    [[nodiscard]] virtual core::Result<std::monostate> stop_preview() { return stop_stream(); }
    // Return only after SDK buffers have been released and the published image owns its data.
    [[nodiscard]] virtual core::Result<CameraFrame> capture(const CameraCaptureRequest& request, std::stop_token stop) = 0;
    [[nodiscard]] virtual core::Result<std::monostate> finish() { close(); return std::monostate{}; }
    virtual void close() noexcept = 0;
};

// A persistent simulated physical device. Hardware mode normally receives a
// periodic pulse. Tests may disable that source and drive individual pulses.
class SimulatedCamera final : public CameraDevice {
public:
    explicit SimulatedCamera(bool line_scan = false);
    ~SimulatedCamera() override;
    SimulatedCamera(const SimulatedCamera&) = delete;
    SimulatedCamera& operator=(const SimulatedCamera&) = delete;
    void set_connected(bool connected);
    void set_connect_latency(std::chrono::milliseconds latency);
    [[nodiscard]] bool wait_until_connecting(std::chrono::steady_clock::time_point deadline);
    void set_periodic_hardware_pulses(bool enabled);
    void pulse(std::optional<std::uint64_t> device_frame_number = {});
    [[nodiscard]] bool wait_until_armed(std::chrono::steady_clock::time_point deadline);
    void fail_next(std::int64_t native_code);
    void fail_next_finish(std::int64_t native_code);
    void fail_next_restore(std::int64_t native_code);
    struct Observation {
        double exposure_us{}, gain{};
        bool continuous_exposure{}, continuous_gain{};
        std::uint64_t exposure_once_commands{}, gain_once_commands{};
        std::optional<std::string> hardware_line;
    };
    [[nodiscard]] Observation observation() const;
    [[nodiscard]] core::Result<std::monostate> connect() override;
    [[nodiscard]] bool connected() const override;
    [[nodiscard]] CameraCapabilities capabilities() const override;
    [[nodiscard]] core::Result<std::monostate> user_set(bool save) override;
    [[nodiscard]] CameraCurrentSettings current_settings() const override;
    [[nodiscard]] core::Result<std::monostate> apply_base(const CameraBaseSettings&) override;
    [[nodiscard]] core::Result<std::monostate> start_stream(core::CameraMode) override;
    [[nodiscard]] core::Result<std::monostate> pulse_output() override;
    [[nodiscard]] bool acquiring() const override;
    [[nodiscard]] core::Result<std::monostate> stop_stream() override;
    struct ConnectionCounts { std::uint64_t opens{}, closes{}; };
    [[nodiscard]] ConnectionCounts connection_counts() const;
    [[nodiscard]] core::Result<CameraFrame> capture(const CameraCaptureRequest& request, std::stop_token stop) override;
    [[nodiscard]] core::Result<std::monostate> finish() override;
    void close() noexcept override;
private:
    struct State;
    std::unique_ptr<State> state_;
    bool line_scan_{};
};

// Returns the same SIM-001 endpoint used by the device resource provider.
[[nodiscard]] std::shared_ptr<SimulatedCamera> simulated_camera();
[[nodiscard]] std::shared_ptr<SimulatedCamera> simulated_camera(std::string_view serial);
struct CameraAcquisitionSettings {
    core::CameraMode mode{core::CameraMode::Single};
    std::chrono::milliseconds timeout{1000};
    bool operator==(const CameraAcquisitionSettings&) const = default;
};
struct CameraConnectionSettings {
    bool enabled{true};
    bool auto_reconnect{true};
    std::chrono::milliseconds reconnect_timeout{30000};
    bool operator==(const CameraConnectionSettings&) const = default;
};
enum class CameraPhase { Disabled, Offline, Connecting, Connected, Reconnecting, InitializationFailed };
struct CameraLoadProgress {
    std::chrono::milliseconds elapsed, limit;
};
struct CameraStatus {
    CameraPhase phase{CameraPhase::Offline};
    std::size_t reconnect_attempts{};
    std::optional<core::Diagnostic> last_error{};
    std::optional<CameraLoadProgress> loading{};
};
[[nodiscard]] core::Result<core::ConfigValue> camera_device_config(std::string_view serial, unsigned strobe_channels = 0,
    std::optional<CameraAcquisitionSettings> acquisition = {}, std::optional<CameraConnectionSettings> connection = CameraConnectionSettings{},
    std::optional<CameraBaseSettings> base = {});
[[nodiscard]] core::Result<std::optional<CameraBaseSettings>> camera_base_settings(const core::ResourceDefinition& device);
[[nodiscard]] core::Result<std::optional<CameraBaseSettings>> camera_draft_base_settings(const core::ResourceDefinition& device);
[[nodiscard]] std::vector<std::string> camera_monitor_writes(const CameraBaseSettings& base);
[[nodiscard]] core::Result<std::string> camera_serial(const core::ResourceDefinition& device);
[[nodiscard]] core::Result<unsigned> camera_strobe_channels(const core::ResourceDefinition& device);
[[nodiscard]] core::Result<std::optional<CameraAcquisitionSettings>> camera_acquisition_settings(const core::ResourceDefinition& device);
[[nodiscard]] core::Result<std::optional<CameraConnectionSettings>> camera_connection_settings(const core::ResourceDefinition& device);

class CameraLease final : public core::ResourceLease {
public:
    ~CameraLease() override;
    CameraLease(const CameraLease&) = delete;
    CameraLease& operator=(const CameraLease&) = delete;
    [[nodiscard]] const std::string& serial() const noexcept;
    [[nodiscard]] const std::optional<CameraAcquisitionSettings>& acquisition_settings() const noexcept;
    // Managed stream only. The callback commits a prepared admission without acquiring device resources.
    [[nodiscard]] bool while_stream_current(const std::function<void()>& admit) const;
    // Ends this access. Managed accesses never close another node's device.
    [[nodiscard]] core::Result<std::monostate> finish() const;
    [[nodiscard]] core::Result<CameraFrame> capture(const core::CoordinateSystemId& coordinates,
        core::CameraMode mode, std::chrono::milliseconds timeout, std::stop_token stop = {},
        CameraCaptureControls controls = {}) const;
private:
    friend class ManagedCamera;
    friend core::Result<std::shared_ptr<CameraLease>> open_camera(const core::ResourceDefinition&,const std::filesystem::path&);
    struct Connection;
    CameraLease(core::ResourceReference ref, std::unique_ptr<Connection> connection);
    std::unique_ptr<Connection> connection_;
};

// Validates the saved device configuration and reserves its adapter+serial.
// The backend opens on first capture. Concurrent leases for aliases of the same
// endpoint are rejected until physical exit and close release the reservation.
[[nodiscard]] core::Result<std::shared_ptr<CameraLease>> open_camera(const core::ResourceDefinition& device,
    const std::filesystem::path& solution_directory = {});
[[nodiscard]] core::Result<std::shared_ptr<CameraDevice>> open_mvs_camera(std::string_view serial, const CameraLocator& locator = {});

// One logical camera in a solution. Creation validates configuration without I/O.
struct CameraDebugFrame {
    std::optional<CameraFrame> frame{};
    bool passive{};
};
class CameraDebugSession {
public:
    virtual ~CameraDebugSession() = default;
    // Generation fence only; never calls the driver. Safe on the UI thread.
    [[nodiscard]] virtual bool same_connection() const = 0;
    [[nodiscard]] virtual core::Result<std::monostate> save_user_set() = 0;
    [[nodiscard]] virtual core::Result<CameraCurrentSettings> current_settings() const = 0;
    [[nodiscard]] virtual bool current() const = 0;
    [[nodiscard]] virtual core::Result<std::monostate> set_acquisition(bool start) = 0;
    [[nodiscard]] virtual core::Result<std::monostate> pulse_output() = 0;
    [[nodiscard]] virtual bool acquiring() const = 0;
    [[nodiscard]] virtual CameraCapabilities capabilities() const = 0;
    [[nodiscard]] virtual core::Result<CameraDebugFrame> next(core::CameraMode mode,
        std::chrono::milliseconds timeout, bool continuous_preview, std::stop_token stop) = 0;
};

class ManagedCamera final {
public:
    [[nodiscard]] static core::Result<std::shared_ptr<ManagedCamera>> create(const core::ResourceDefinition& resource,
        const std::filesystem::path& solution_directory = {});
    ~ManagedCamera();
    // Future physical connection edges only. Registering does not open the camera.
    void observe_connection(std::function<void(bool)> observer);
    void activate();
    void solution_loaded();
    [[nodiscard]] CameraStatus status() const;
    [[nodiscard]] core::Result<std::shared_ptr<CameraLease>> borrow(bool trigger_stream = false);
    [[nodiscard]] core::Result<std::shared_ptr<CameraDebugSession>> debug();
    [[nodiscard]] std::optional<CameraCapabilities> capabilities() const;
    [[nodiscard]] core::Result<std::monostate> update_base(const core::ResourceDefinition& resource);
    [[nodiscard]] core::Result<std::monostate> connect();
    [[nodiscard]] core::Result<std::monostate> disconnect();
    [[nodiscard]] bool connected() const;
private:
    struct State;
    explicit ManagedCamera(std::unique_ptr<State>);
    std::unique_ptr<State> state_;
};

} // namespace visionpro::infrastructure
