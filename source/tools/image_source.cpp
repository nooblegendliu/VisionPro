#include "image_source.hpp"
#include "image_source_model.hpp"
#include "image_source_pixels.hpp"
#ifdef VISIONPRO_WITH_OPENCV
#include "vision/image_file_decode.hpp"
#endif

#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/file_resources.hpp>

#include <algorithm>
#include <limits>
#include <numeric>
#include <set>

namespace visionpro::tools {
namespace {
using namespace core;
using namespace infrastructure;
using image_source::key;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

// A checked adapter failure crosses helpers and is converted to a ToolCompletion by the worker.
template<class T> T take(Result<T> value)
{
    if (auto* failure = std::get_if<Diagnostic>(&value)) { throw std::move(*failure); }
    return std::get<T>(std::move(value));
}
[[noreturn]] void fail(ErrorCode code, std::string message)
{ throw Diagnostic{code, Severity::Error, {}, std::move(message)}; }

template<class Range> const auto& argument(const Range& values, std::string_view id)
{
    const auto item = std::ranges::find_if(values, [&](const auto& value){ return value.id.text() == id; });
    if (item == values.end()) { fail(ErrorCode::MissingRequiredValue, "Image source requires " + std::string(id)); }
    return item->value;
}

struct Settings {
    const InvocationContextData& call;
    const ConfigValue& fixed(std::string_view id) const { return argument(call.configuration.data().parameters, id); }
    const DataValue& bound(std::string_view id) const { return argument(call.parameters, id); }
    bool flag(std::string_view id) const { return *fixed(id).as_bool(); }
    std::int64_t number(std::string_view id) const { return *fixed(id).as_int64(); }
    std::string_view choice(std::string_view id) const { return fixed(id).as_enum()->text(); }
    CoordinateSystemId origin(std::string_view id) const {
        const auto& point = *fixed(id).as_point2d();
        if (point.unit != MeasurementUnit::Pixel || point.x != 0 || point.y != 0) {
            fail(ErrorCode::CoordinateMismatch, "Image origin must be (0,0) in pixels.");
        }
        return point.coordinate_frame;
    }
};

DataValue text(std::string_view value) { return take(DataValue::string(value)); }
std::string path_text(const fs::path& path)
{
    const auto value = path.generic_u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}
fs::path native_path(std::string_view value)
{ return fs::path{std::u8string(value.begin(), value.end())}; }

struct State {
    explicit State(const DataValue& value)
        : type(value.type()), published(*value.field(key<FieldId>("published"))->as_int64()),
          cursor(*value.field(key<FieldId>("cursor"))->as_int64()), previous(*value.field(key<FieldId>("previous"))),
          cache(*value.field(key<FieldId>("cache"))), seen(*value.field(key<FieldId>("seen"))),
          folder_root(*value.field(key<FieldId>("folder_root"))->as_string()) {}
    DataValue value() const {
        return take(DataValue::record(type, {{key<FieldId>("published"), DataValue::integer(published)},
            {key<FieldId>("cursor"), DataValue::integer(cursor)}, {key<FieldId>("previous"), previous}, {key<FieldId>("cache"), cache},
            {key<FieldId>("seen"), seen}, {key<FieldId>("folder_root"), text(folder_root)}}));
    }
    DataType type;
    std::int64_t published;
    std::int64_t cursor;
    DataValue previous;
    DataValue cache;
    DataValue seen;
    std::string folder_root;
};

void put(ToolCompletion& result, std::string_view id, OutputContent content)
{
    const auto item = std::ranges::find_if(result.outputs, [&](const auto& out){ return out.id.text() == id; });
    if (item != result.outputs.end()) { item->content = std::move(content); }
}

struct SourceFrame {
    ImageFrame pixels;
    std::optional<fs::path> path{};
    std::size_t file_index{};
    bool final_file{};
};

#ifdef VISIONPRO_WITH_OPENCV
ImageHandle decode(const Settings& settings, std::span<const std::byte> bytes)
{
    const auto mode = settings.choice("decode_mode");
    auto image = take(vision::decode_file_image(bytes, mode == "Gray8" ? vision::FileImageDecodeMode::Gray8 :
        vision::FileImageDecodeMode::Native8, settings.origin("frame_origin")));
    return mode == "RGB24" ? take(image_source::convert(image, ChannelOrder::RGB)) : image;
}

ImageHandle load_member(const Settings& settings, State& state, const fs::path& path,
    std::optional<std::string_view> digest, std::optional<LocalImageVersion> expected = {})
{
    const auto capacity = static_cast<std::size_t>(settings.number("cache_size"));
    const auto name = path_text(path);
    const auto version = local_image_version(path);
    if (expected && version != expected) {
        fail(ErrorCode::ResourceVersionMismatch, "图片已发生变化，请重新选择：" + name);
    }
    const bool cacheable = capacity && version && version->size <= INT64_MAX;
    auto verified = digest ? take(read_file_bytes(path, digest)) : nullptr;
    if (cacheable && !settings.call.local_image && !expected) {
        for (const auto& item : *state.cache.elements()) {
            if (*item.field(key<FieldId>("path"))->as_string() == name
                && *item.field(key<FieldId>("stamp"))->as_int64() == version->written
                && *item.field(key<FieldId>("changed"))->as_int64() == version->changed
                && *item.field(key<FieldId>("size"))->as_int64() == static_cast<std::int64_t>(version->size)) {
                return item.field(key<FieldId>("frame"))->as_image()->image;
            }
        }
    }
    auto bytes = verified ? std::move(verified) : take(read_file_bytes(path));
    auto image = decode(settings, *bytes);
    if (version && local_image_version(path) != version) {
        fail(ErrorCode::ResourceVersionMismatch, "读取时图片已发生变化，请重新选择：" + name);
    }
    if (cacheable) {
        auto entries = *state.cache.elements();
        std::erase_if(entries, [&](const auto& item){ return *item.field(key<FieldId>("path"))->as_string() == name; });
        if (entries.size() >= capacity) { entries.erase(entries.begin()); }
        const auto type = *state.cache.type().element_type();
        entries.push_back(take(DataValue::record(type, {{key<FieldId>("path"), text(name)},
            {key<FieldId>("stamp"), DataValue::integer(version->written)}, {key<FieldId>("changed"), DataValue::integer(version->changed)},
            {key<FieldId>("size"), DataValue::integer(static_cast<std::int64_t>(version->size))},
            {key<FieldId>("frame"), take(DataValue::image({image, {}, {}}))}})));
        state.cache = take(DataValue::list(type, entries));
    }
    return image;
}
#endif

std::optional<SourceFrame> local_frame(const Settings& settings, State& state, std::stop_token stop)
{
#ifndef VISIONPRO_WITH_OPENCV
    (void)settings; (void)state; (void)stop;
    fail(ErrorCode::MissingCapability, "File image decoding requires the OpenCV build.");
#else
    const FileResourceLease* single = nullptr;
    const FileSequenceLease* sequence = nullptr;
    std::span<const fs::path> files;
    std::vector<fs::path> directory;
    std::size_t initial = 0;
    std::size_t count = 0;
    const auto& pick = settings.call.local_image;
    const bool folder_event = settings.flag("subscribe_folder") && settings.call.changed_image_files.has_value();
    if (settings.flag("subscribe_folder")) {
        const auto& folder = *settings.bound("folder_path").as_string();
        if (folder_event && settings.call.changed_image_files->empty()) { return {}; }
        if (state.folder_root != folder) {
            state.folder_root = folder;
            state.cursor = -1;
            state.previous = DataValue::none(DataType::image());
            state.seen = take(DataValue::list(DataType::string(), {}));
            state.cache = take(DataValue::list(*state.cache.type().element_type(), {}));
        }
        directory = take(image_directory_files(native_path(folder)));
        files = directory;
        count = files.size();
    } else {
        if (settings.call.resources.size() != 1) { fail(ErrorCode::InvalidResource, "Select one file or one image sequence."); }
        const auto* lease = settings.call.resources.front().lease.get();
        single = dynamic_cast<const FileResourceLease*>(lease);
        if (single) { count = 1; }
        else if ((sequence = dynamic_cast<const FileSequenceLease*>(lease))) {
            files = sequence->files(); initial = sequence->initial_index(); count = files.size();
        } else { fail(ErrorCode::ResourceKindMismatch, "Local image source needs a file or sequence lease."); }
    }
    const auto configured_index = [sequence](std::size_t position) {
        return sequence ? sequence->configured_index(position) : position;
    };
    if (pick) {
        // Resolve only against the actual lease/listing. Never read an arbitrary UI path.
        const auto requested = native_path(pick->path).lexically_normal();
        if (folder_event || !requested.is_absolute() || (!pick->debug && settings.flag("auto_next"))
            || (settings.flag("subscribe_folder") ? pick->resource.has_value()
                : pick->resource != settings.call.resources.front().lease->reference().id)) {
            fail(ErrorCode::InvalidRunRequest, "图片来源已改变，请重新选择图片。");
        }
        for (std::size_t index = 0; index < count; ++index) {
            const auto& path = single ? single->path() : files[index];
            if (pick->resource && pick->index != configured_index(index)) { continue; }
            std::error_code io;
            if (path.lexically_normal() != requested && (!pick->resource || !fs::equivalent(path, requested, io) || io)) { continue; }
            if (!pick->debug && settings.flag("selected_only")) {
                const auto& selection = *settings.fixed(pick->resource ? "selected_indices" : "selected_files").elements();
                if (std::ranges::none_of(selection, [&](const auto& entry) {
                    return pick->resource ? *entry.as_int64() == static_cast<std::int64_t>(pick->index)
                        : *entry.as_string() == path_text(path.filename());
                })) { fail(ErrorCode::InputUnavailable, "固定图片未勾选，请重新选择图片。"); }
            }
            if (single && pick->version && local_image_version(path) != pick->version) {
                fail(ErrorCode::ResourceVersionMismatch, "图片已更改，请重新选择：" + pick->path);
            }
            auto image = single ? decode(settings, single->bytes())
                : load_member(settings, state, path, sequence ? sequence->digest(index) : std::nullopt, pick->version);
            return SourceFrame{{std::move(image), {}, {}}, path, configured_index(index), false};
        }
        fail(ErrorCode::InputUnavailable, "指定图片已移除或不可用，请重新选择：" + pick->path);
    }
    if (!count && settings.flag("subscribe_folder")) {
        if (folder_event) { return {}; }
        fail(ErrorCode::InputUnavailable, "订阅文件夹内暂无可读取的图片。");
    }
    std::vector<std::size_t> active;
    if (settings.flag("selected_only") && settings.flag("subscribe_folder")) {
        std::set<std::string> selected;
        for (const auto& item : *settings.fixed("selected_files").elements()) { selected.insert(*item.as_string()); }
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (selected.contains(path_text(files[i].filename()))) { active.push_back(i); }
        }
        if (active.empty()) {
            if (settings.call.changed_image_files) { return {}; }
            fail(ErrorCode::InputUnavailable, "None of the selected image files are present in this directory.");
        }
    } else if (settings.flag("selected_only")) {
        const auto configured_count = sequence ? sequence->configured_count() : count;
        std::set<std::size_t> wanted;
        for (const auto& selected : *settings.fixed("selected_indices").elements()) {
            const auto index = *selected.as_int64();
            if (index < 0 || static_cast<std::uint64_t>(index) >= configured_count) {
                fail(ErrorCode::IndexOutOfRange, "Selected file index is outside the current image sequence.");
            }
            wanted.insert(static_cast<std::size_t>(index));
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (wanted.contains(configured_index(i))) { active.push_back(i); }
        }
        if (active.empty()) { fail(ErrorCode::InputUnavailable, "No selected image is available to run."); }
    } else {
        if (!count) { fail(ErrorCode::InputUnavailable, "The image sequence is empty."); }
        active.resize(count);
        std::iota(active.begin(), active.end(), std::size_t{0});
    }
    // A new lease can omit a different set of files on every invocation.
    if (sequence && state.cursor >= 0) { initial = static_cast<std::size_t>(state.cursor); }
    auto start = std::ranges::lower_bound(active, initial, {}, configured_index);
    const auto first = start == active.end() ? 0 : static_cast<std::size_t>(start - active.begin());
    auto cursor = sequence || state.cursor < 0 ? first : static_cast<std::size_t>(state.cursor);
    if (folder_event) {
        std::set<fs::path> changed;
        for (const auto& path : *settings.call.changed_image_files) { changed.insert(native_path(path).lexically_normal()); }
        const auto match = std::ranges::find_if(active, [&](auto index){ return changed.contains(files[index].lexically_normal()); });
        if (match == active.end()) { return {}; }
        cursor = static_cast<std::size_t>(match - active.begin());
    } else if (settings.flag("subscribe_folder") && settings.flag("auto_next")) {
        std::vector<std::string> versions;
        for (const auto index : active) {
            auto name = path_text(files[index]);
            // A replaced member participates again even if the path did not change.
            if (const auto version = local_image_version(files[index])) {
                name += "|" + std::to_string(version->size) + "|" + std::to_string(version->written)
                    + "|" + std::to_string(version->changed);
            }
            versions.push_back(std::move(name));
        }
        const std::set<std::string> present(versions.begin(), versions.end());
        std::set<std::string> seen;
        for (const auto& path : *state.seen.elements()) {
            if (present.contains(*path.as_string())) { seen.insert(*path.as_string()); }
        }
        const auto next = std::ranges::find_if(versions, [&](const auto& item) { return !seen.contains(item); });
        if (next == versions.end()) { seen.clear(); }
        const auto position = next == versions.end() ? 0 : static_cast<std::size_t>(next - versions.begin());
        seen.insert(versions[position]);
        std::vector<DataValue> values;
        for (const auto& member : seen) { values.push_back(text(member)); }
        state.seen = take(DataValue::list(DataType::string(), values));
        cursor = position;
    }
    // The last dispatched image already signals EndContinuous to the controlling host.
    // A later explicit invocation begins the next pass.
    const auto position = cursor % active.size();
    const auto index = active[position];
    const auto& path = single ? single->path() : files[index];
    auto image = single ? decode(settings, single->bytes()) :
        load_member(settings, state, path, sequence ? sequence->digest(index) : std::nullopt, settings.call.directory_version);
    // A fixed legacy/single file remains runnable on each explicit call.
    const bool advancing = settings.flag("auto_next") && !single;
    const bool final = !folder_event && settings.flag("auto_next") && settings.flag("stop_at_end") && (settings.flag("subscribe_folder")
        ? state.seen.elements()->size() == active.size() : position + 1 == active.size());
    const auto next_position = advancing ? position + 1 : position;
    // Restart at the beginning of the configured list. An earlier missing
    // file may be restored between the final frame and the next invocation.
    state.cursor = next_position == active.size() ? 0
        : static_cast<std::int64_t>(sequence ? configured_index(active[next_position]) : next_position);
    if (advancing && !folder_event) {
        const auto ahead = std::min(static_cast<std::size_t>(settings.number("cache_size")), active.size() - 1);
        for (std::size_t offset = 1; offset <= ahead && !stop.stop_requested(); ++offset) {
            if (settings.flag("stop_at_end") && position + offset >= active.size()) { break; }
            const auto next = active[(position + offset) % active.size()];
            try { (void)load_member(settings, state, files[next], sequence ? sequence->digest(next) : std::nullopt); }
            catch (const Diagnostic&) {
                // A speculative decode must not change the current frame or consume the failed member.
                // The owning invocation reports its error if that member is actually selected.
                break;
            }
        }
    }
    return SourceFrame{{std::move(image), {}, {}}, path, configured_index(index), final};
#endif
}

SourceFrame input_frame(const Settings& settings)
{
    const auto& frame = argument(settings.call.inputs, "image");
    if (!frame.as_image()) { fail(ErrorCode::InvalidImage, "The delivered input must contain an image."); }
    if (settings.choice("source_type") == "Camera" && !frame.as_image()->frame) {
        fail(ErrorCode::InvalidImage, "A delivered camera image requires a frame identity.");
    }
    return {*frame.as_image()};
}

SourceFrame capture(const Settings& settings, std::stop_token stop, ToolCompletion& result)
{
    const auto& leases = settings.call.resources;
    const auto* lease = leases.size() == 1 ? dynamic_cast<const CameraLease*>(leases.front().lease.get()) : nullptr;
    if (!lease) { fail(ErrorCode::InvalidResource, "Camera acquisition requires its solution camera resource."); }
    auto acquisition = lease->acquisition_settings();
    if (!acquisition) {
        const auto choice = settings.choice("mode");
        const auto mode = choice == "Single" ? CameraMode::Single : choice == "Continuous" ? CameraMode::Continuous :
            choice == "Software" ? CameraMode::Software : CameraMode::Hardware;
        acquisition = CameraAcquisitionSettings{mode, std::chrono::milliseconds{settings.number("timeout_ms")}};
    }
    CameraCaptureControls controls;
    if (settings.flag("control_exposure")) { controls.exposure_us = *settings.bound("exposure_us").as_float64(); }
    if (settings.flag("control_gain")) { controls.gain = *settings.bound("gain").as_float64(); }
    if (settings.call.still_enabled && !settings.call.still_enabled()) {
        fail(ErrorCode::SourceCancelled, "流程已禁用，本次取图已取消。");
    }
    auto acquired = lease->capture(settings.origin("frame_origin"), acquisition->mode, acquisition->timeout, stop,
        controls, settings.call.still_enabled);
    auto finished = lease->finish();
    if (auto* bad = std::get_if<Diagnostic>(&acquired)) {
        // Only the driver knows whether the command was accepted. The lease
        // can override the node mode and deadline, so check the actual request.
        if (bad->software_trigger_timeout &&
            (acquisition->mode != CameraMode::Software || bad->code != ErrorCode::SourceTimedOut ||
             bad->location.resource != lease->reference().id ||
             bad->software_trigger_timeout->timeout != acquisition->timeout)) {
            bad->software_trigger_timeout.reset();
        }
        bad->location.resource = lease->reference().id;
        result.diagnostics = std::move(bad->related);
        bad->related.clear();
        if (auto* close_bad = std::get_if<Diagnostic>(&finished)) { result.diagnostics.push_back(*close_bad); }
        throw std::move(*bad);
    }
    take(std::move(finished));
    auto frame = std::get<CameraFrame>(std::move(acquired));
    result.timings.push_back({TimingScope::ToolModule, TimingSource::AdapterReported, frame.device_duration_unit,
        frame.device_duration, key<SchemaId>("camera")});
    return {std::move(frame.image)};
}

void camera_results(ToolCompletion& result, const SourceFrame& source)
{
    if (source.pixels.frame) {
        const auto seq = source.pixels.frame->sequence;
        if (seq > INT64_MAX) { fail(ErrorCode::SizeOverflow, "Camera sequence exceeds Int64."); }
        put(result, "frame_number", DataValue::integer(static_cast<std::int64_t>(seq)));
    }
    if (!source.pixels.acquisition) {
        for (const auto id : {"serial", "timestamp_source", "device_ticks", "tick_frequency_hz", "device_frame_number",
                              "camera_frame_number", "lost_frames", "lost_packets", "acquire_failures"}) {
            put(result, id, NotProduced{OutputAbsenceReason::ToolDidNotProduce});
        }
        return;
    }
    const auto& camera = *source.pixels.acquisition;
    if (!camera.serial.empty()) { put(result, "serial", text(camera.serial)); }
    else { put(result, "serial", NotProduced{OutputAbsenceReason::ToolDidNotProduce}); }
    if (!camera.timestamp_source.empty()) { put(result, "timestamp_source", text(camera.timestamp_source)); }
    else { put(result, "timestamp_source", NotProduced{OutputAbsenceReason::ToolDidNotProduce}); }
    const auto legacy = [&](std::string_view name, std::optional<std::uint64_t> number) {
        put(result, name, number ? DataValue::some(text(std::to_string(*number))) : DataValue::none(DataType::string()));
    };
    legacy("device_ticks", camera.device_ticks); legacy("tick_frequency_hz", camera.tick_frequency_hz);
    legacy("device_frame_number", camera.device_frame_number);
    const auto metric = [&](std::string_view name, std::optional<std::uint64_t> value) {
        if (!value) { put(result, name, NotProduced{OutputAbsenceReason::ToolDidNotProduce}); return; }
        if (*value > INT64_MAX) {
            put(result, name, NotProduced{OutputAbsenceReason::ToolDidNotProduce});
            Diagnostic issue{ErrorCode::SizeOverflow, Severity::Warning, {}, "Device metric exceeds Int64."};
            issue.location.output = key<OutputId>(name);
            result.diagnostics.push_back(std::move(issue));
            return;
        }
        put(result, name, DataValue::integer(static_cast<std::int64_t>(*value)));
    };
    metric("camera_frame_number", camera.device_frame_number); metric("lost_frames", camera.lost_frames);
    metric("lost_packets", camera.lost_packets); metric("acquire_failures", camera.acquire_failures);
}

void publish_image(ToolCompletion& result, const std::string& name, const ImageFrame& frame)
{
    const auto format = frame.image.format();
    const auto order = format.order;
    if (format.depth != PixelDepth::UInt8 || (order != ChannelOrder::Mono && order != ChannelOrder::RGB && order != ChannelOrder::BGR)) {
        fail(ErrorCode::UnsupportedPixelFormat, "Image source output requires UInt8 Mono, RGB or BGR.");
    }
    put(result, name, take(DataValue::image(frame)));
    put(result, name + "_width", DataValue::integer(static_cast<std::int64_t>(frame.image.width())));
    put(result, name + "_height", DataValue::integer(static_cast<std::int64_t>(frame.image.height())));
    put(result, name == "image" ? "pixel_format" : name + "_pixel_format",
        DataValue::integer(order == ChannelOrder::Mono ? 17301505 : order == ChannelOrder::RGB ? 35127316 : 35127317));
}

void execute(const InvocationContextData& call, ToolCompletion& result, std::stop_token stop)
{
    const Settings settings{call};
    for (const auto& output : call.configuration.data().tool.outputs) {
        result.outputs.push_back({output.id, NotProduced{OutputAbsenceReason::ConditionNotMet}});
    }
    if (settings.flag("filter_enabled")) {
        const auto* message = settings.bound("message").optional_value();
        const auto& filter = *settings.fixed("trigger_text").as_string();
        if (!message || (!filter.empty() && *message->as_string() != filter)) {
            result.flow = InvocationFlow::CloseBranch;
            return;
        }
    }
    if (!call.state) { fail(ErrorCode::InvalidState, "Image source needs node session state."); }
    State state{take(call.state->read())};
    const auto type = settings.choice("source_type");
    const auto* subscribed = type == "Local" ? settings.bound("sn_subscription").optional_value() : nullptr;
    const auto base = subscribed ? *subscribed->as_int64() : settings.number("sn_initial");
    const auto advance = subscribed ? std::int64_t{1} : state.published;
    if (base > INT64_MAX - advance || state.published == INT64_MAX) { fail(ErrorCode::IdentityExhausted, "Image SN exceeds Int64."); }
    std::optional<SourceFrame> source;
    if (type == "Local") { source = local_frame(settings, state, stop); }
    else if (type == "Camera" && settings.choice("camera_input") == "Acquire") { source = capture(settings, stop, result); }
    else { source = input_frame(settings); }
    if (!source) {
        result.flow = InvocationFlow::CloseBranch;
        if (settings.flag("subscribe_folder")) { take(call.state->write(state.value())); }
        return;
    }
    const auto& raw = source->pixels;
    const bool split = type == "Camera" && raw.acquisition && !raw.acquisition->strobe_channels.empty();
    if (split) {
        // Delivered frames can bypass the local camera lease. Validate all
        // planes before publishing anything, even when only Mono8 is wanted.
        const auto& planes = raw.acquisition->strobe_channels;
        if (planes.size() > 3) { fail(ErrorCode::InvalidImage, "分时频闪拆图最多支持三路。"); }
        for (std::size_t i = 0; i < planes.size(); ++i) {
            const auto& part = planes[i];
            if (raw.image.height() % planes.size() || part.height() != raw.image.height() / planes.size() ||
                part.width() != raw.image.width() || part.format() != raw.image.format() ||
                part.shares_storage_with(raw.image) || std::ranges::any_of(std::span(planes).first(i),
                    [&](const auto& other) { return part.shares_storage_with(other); })) {
                fail(ErrorCode::InvalidImage, "分时频闪子图不完整，或与原图尺寸、格式、缓冲区不匹配。");
            }
        }
    }
    auto main = raw;
    if (settings.flag("stitch")) {
        const bool clear = settings.flag("clear_on_trigger") && *settings.bound("clear_value").as_int64() != 0;
        const auto previous = clear ? nullptr : state.previous.optional_value();
        main.image = take(image_source::stitch(raw.image, previous ? &previous->as_image()->image : nullptr,
            static_cast<std::size_t>(settings.number("stitch_start")), static_cast<std::size_t>(settings.number("stitch_height")),
            settings.origin("stitch_origin")));
        // A composite has new coordinates. Preserve its device facts and publish the sensor planes separately.
        if (main.acquisition) { main.acquisition->strobe_channels.clear(); }
        state.previous = DataValue::some(take(DataValue::image(raw)));
    }
    if (split && settings.flag("output_mono8")) {
        main.image = take(image_source::convert(main.image, ChannelOrder::Mono));
        main.acquisition->strobe_channels.clear();
    } else {
        if (settings.flag("output_mono8") && main.image.format().order != ChannelOrder::Mono) {
            auto gray = main;
            gray.image = take(image_source::convert(main.image, ChannelOrder::Mono));
            publish_image(result, "gray_image", gray);
        }
        if (split) {
            for (std::size_t i = 0; i < raw.acquisition->strobe_channels.size(); ++i) {
                publish_image(result, "image_" + std::to_string(i + 1), {raw.acquisition->strobe_channels[i], raw.frame, raw.captured_at});
            }
        }
    }
    publish_image(result, "image", main);
    if (source->path) {
        result.local_image_index = source->file_index;
        put(result, "file_path", text(path_text(*source->path)));
        const auto& names = *settings.fixed("source_names").elements();
        // Imported names belong to the configured files, never to a live directory listing.
        const bool named = !settings.flag("subscribe_folder") && source->file_index < names.size()
            && !names[source->file_index].as_string()->empty();
        put(result, "file_name", named ? text(*names[source->file_index].as_string()) : text(path_text(source->path->filename())));
    }
    if (type == "Camera") { camera_results(result, *source); }
    put(result, "sn", DataValue::integer(base + advance));
    ++state.published;
    if (stop.stop_requested()) { fail(ErrorCode::SourceCancelled, "Image source was cancelled before publication."); }
    take(call.state->write(state.value()));
    if (source->final_file) { result.flow = InvocationFlow::EndContinuous; }
}

class Control final : public InvocationControl {
public:
    std::stop_source stop;
    void request_cancel() override { stop.request_stop(); }
};

class SourceTool final : public ToolInstance {
public:
    explicit SourceTool(const ToolExecutionConfiguration& config) : ToolInstance(config) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion completion) override
    {
        auto control = std::make_shared<Control>();
        auto registered = completion.register_control(control);
        if (const auto* bad = std::get_if<Diagnostic>(&registered)) { return *bad; }
        const auto token = control->stop.get_token();
        const auto identity = context->data().identity;
        auto work = [context = std::move(context), completion, token]() mutable {
            const auto start = Clock::now();
            ToolCompletion result{context->data().identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated, {}, {}};
            try {
                execute(context->data(), result, token);
                put(result, "elapsed_ms", take(DataValue::real(std::chrono::duration<double, std::milli>(Clock::now()-start).count())));
            } catch (const Diagnostic& issue) {
                result.status = issue.code == ErrorCode::SourceTimedOut ? ToolCompletionStatus::TimedOut :
                    issue.code == ErrorCode::SourceCancelled ? ToolCompletionStatus::Cancelled : ToolCompletionStatus::Failed;
                result.outputs.clear();
                result.flow = InvocationFlow::Continue;
                result.diagnostics.insert(result.diagnostics.begin(), issue);
                for (auto& diagnostic : result.diagnostics) {
                    diagnostic.location.invocation = result.identity.invocation;
                    diagnostic.location.node = result.identity.invocation.node;
                    diagnostic.location.workflow = context->data().configuration.data().workflow;
                    diagnostic.location.tool = context->data().configuration.data().tool.id;
                }
            } catch (...) {
                result.status = ToolCompletionStatus::Failed;
                result.outputs.clear();
                result.flow = InvocationFlow::Continue;
                result.diagnostics.push_back({ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Image source worker failed."});
            }
            result.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
            context.reset();
            if (auto reported = completion.complete(result); const auto* bad = std::get_if<Diagnostic>(&reported)) {
                result.status = ToolCompletionStatus::Failed;
                result.outputs.clear(); result.timings.clear(); result.flow = InvocationFlow::Continue;
                result.diagnostics = {*bad};
                (void)completion.complete(result);
            }
            (void)completion.mark_exited();
        };
        try {
            std::jthread thread(std::move(work));
            try { thread.detach(); } catch (...) { control->request_cancel(); }
        } catch (...) {
            ToolCompletion failure{identity, ToolCompletionStatus::Failed, ToolJudgement::NotEvaluated, {},
                {{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Could not launch image source worker."}}};
            (void)completion.complete(failure);
            (void)completion.mark_exited();
        }
        return InvocationStart{AsynchronousInvocation{control}};
    }
};

class Factory final : public ToolInstanceFactory {
public:
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    { return std::shared_ptr<ToolInstance>(std::make_shared<SourceTool>(config)); }
};
}

core::ToolRegistration image_source_registration()
{
    auto tool = image_source::descriptor();
    const auto schema = tool.schema.id;
    return {std::move(tool), {schema, 1, 1, {}}, std::make_shared<Factory>()};
}
}
