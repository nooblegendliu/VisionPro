#include "threshold.hpp"
#include "descriptor_fields.hpp"
#include "region_geometry.hpp"
#include "region_support.hpp"

#include <visionpro/workflow/threshold_migration.hpp>

#include <algorithm>

namespace visionpro::tools::vision {

core::ToolDescriptor threshold_descriptor()
{
    using namespace descriptor_fields;
    auto tool = descriptor("visionpro.image.threshold", "图像二值化");
    tool.config_version = workflow::threshold_config_version;
    tool.schema.version = workflow::threshold_config_version;
    const auto mode = std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.image.threshold.mode"), schema_version,
        {{key<EnumMemberId>("Binary"), "Binary"}, {key<EnumMemberId>("BinaryInverse"), "Binary inverse"}}));
    auto threshold = subscribable_parameter("threshold", DataType::integer());
    threshold.constraints.integer_range = IntegerRange{0, 255};
    tool.parameters = {subscribable_parameter("roi", DataType::region2d(), pixels),
        std::move(threshold), fixed_parameter("mode", mode)};
    tool.parameters[0].display_name = "检测区域";
    tool.parameters[1].display_name = "旧版阈值";
    tool.parameters[2].display_name = "旧版方向";
    const auto setting = [&](std::string_view id, std::string label, ConfigValue initial, bool numeric = false) -> ParameterDescriptor& {
        auto p = numeric ? subscribable_parameter(id, initial.type()) : fixed_parameter(id, initial.type());
        p.display_name = std::move(label);
        p.required = false;
        p.default_value = std::move(initial);
        return tool.parameters.emplace_back(std::move(p));
    };
    const auto choice = [&](std::string_view name, std::string label,
        std::initializer_list<std::pair<std::string_view, std::string>> values) -> ParameterDescriptor& {
        std::vector<EnumMember> members;
        for (const auto& [id, text] : values) { members.push_back({key<EnumMemberId>(id), text}); }
        auto type = std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.image.threshold." + std::string(name)), 1, members));
        return setting(name, std::move(label), std::get<ConfigValue>(ConfigValue::enumeration(type, members.front().id)));
    };
    const auto integer = [&](std::string_view id, std::string label, int value, int low, int high) {
        setting(id, std::move(label), ConfigValue::integer(value), true).constraints.integer_range = IntegerRange{low, high};
    };
    setting("method", "二值化类型", std::get<ConfigValue>(ConfigValue::enumeration(workflow::threshold_method_type(),
        key<EnumMemberId>("Hard")))).structural = true;
    choice("roi_mode", "ROI区域类型", {{"Geometry", "图形类型"}, {"Image", "图像类型"}}).structural = true;
    setting("output_mask", "输出掩膜", ConfigValue::boolean(true)).structural = true;
    choice("outside", "ROI外处理", {{"Black", "黑色"}, {"Original", "原图"}});
    integer("low_threshold", "低阈值", 128, 0, 255);
    integer("high_threshold", "高阈值", 255, 0, 255);
    integer("kernel_width", "滤波核宽度", 15, 1, 255);
    integer("kernel_height", "滤波核高度", 15, 1, 255);
    integer("sauvola_width", "滤波核宽度", 15, 1, 255);
    integer("sauvola_height", "滤波核高度", 15, 1, 255);
    integer("gaussian_kernel", "高斯滤波核", 5, 1, 255);
    setting("sigma", "高斯标准差", std::get<ConfigValue>(ConfigValue::real(1)), true);
    choice("comparison", "比较类型", {{"GreaterEqual", "≥"}, {"LessEqual", "≤"}, {"Equal", "="}, {"NotEqual", "≠"}});
    integer("offset", "阈值偏移量", 0, -255, 255);
    setting("k", "校正系数", std::get<ConfigValue>(ConfigValue::real(0.2)), true);
    setting("r", "动态范围", std::get<ConfigValue>(ConfigValue::real(128)), true);
    choice("polarity", "分割类型", {{"Bright", "亮于背景"}, {"Dark", "暗于背景"}});
    tool.specialize = [](ToolDescriptor& selected, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>) {
        const auto found = std::ranges::find(fixed, key<ParameterId>("method"), &FixedToolParameter::id);
        const auto* member = found == fixed.end() ? nullptr : found->value.as_enum();
        const std::string_view method = member ? member->text() : "Hard";
        const auto roi = std::ranges::find(fixed, key<ParameterId>("roi_mode"), &FixedToolParameter::id);
        const bool image_roi = method != "Legacy" && roi != fixed.end() && roi->value.as_enum()
            && roi->value.as_enum()->text() == "Image";
        const auto toggle = std::ranges::find(fixed, key<ParameterId>("output_mask"), &FixedToolParameter::id);
        const bool publish_mask = toggle == fixed.end() || !toggle->value.as_bool() || *toggle->value.as_bool();
        std::erase_if(selected.parameters, [&](const auto& p) {
            const auto name = p.id.text();
            if (name == "roi" || name == "method") { return false; }
            if (name == "mode" || name == "threshold") { return method != "Legacy"; }
            if (name == "outside" || name == "roi_mode" || name == "output_mask") { return method == "Legacy"; }
            if (name == "low_threshold" || name == "high_threshold") { return method != "Hard"; }
            if (name == "kernel_width" || name == "kernel_height") { return method != "Mean"; }
            if (name == "comparison" || name == "offset") { return method != "Mean" && method != "Gaussian"; }
            if (name == "gaussian_kernel" || name == "sigma") { return method != "Gaussian"; }
            return method != "Sauvola";
        });
        if (!image_roi) {
            std::erase_if(selected.inputs, [](const auto& p) { return p.id.text() == "mask_source"; });
        } else {
            auto& roi_field = *std::ranges::find(selected.parameters, key<ParameterId>("roi"), &ParameterDescriptor::id);
            roi_field.type = DataType::optional(DataType::region2d());
            roi_field.required = false;
            roi_field.default_value = ConfigValue::none(DataType::region2d());
            std::erase_if(selected.outputs, [](const auto& p) { return p.id.text() == "effective_roi"; });
        }
        if (!publish_mask) {
            std::erase_if(selected.outputs, [](const auto& p) { return p.id.text().starts_with("mask_"); });
        }
        if (method == "Legacy") {
            std::erase_if(selected.inputs, [](const auto& p) { return p.id.text() == "shield_source"; });
            std::erase_if(selected.outputs, [](const auto& p) {
                return p.id.text() != "binary" && p.id.text() != "roi_mask" && p.id.text() != "effective_roi";
            });
            selected.module_status_output.reset();
        }
    };
    tool.inputs = {input("image", DataType::image(), {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput}, pixels)};
    auto mask_source = input("mask_source", DataType::image(), {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput}, pixels);
    mask_source.display_name = "掩膜图像";
    tool.inputs.push_back(std::move(mask_source));
    auto shields = input("shield_source", DataType::string(),
        {BindingSourceKind::Constant, BindingSourceKind::RunOutput, BindingSourceKind::PublicInput});
    shields.display_name = "屏蔽区来源";
    shields.required = false;
    shields.default_value = std::get<ConfigValue>(ConfigValue::string(""));
    tool.inputs.push_back(std::move(shields));
    tool.outputs = {output("binary", DataType::image(), pixels), output("effective_roi", DataType::region2d(), pixels),
        output("roi_mask", DataType::raster_mask(), pixels)};
    tool.outputs[0].display_name = "输出图像";
    tool.outputs[1].display_name = "有效检测区域";
    tool.outputs[2].display_name = "区域掩膜";
    const auto port = [&](std::string_view id, std::string label, DataType type, ValueSemantics unit = {}) {
        auto result = output(id, type, unit);
        result.display_name = std::move(label);
        tool.outputs.push_back(std::move(result));
    };
    port("mask_image", "输出掩膜图像", DataType::image(), pixels);
    port("image_data", "输出图像数据", DataType::binary());
    port("image_width", "输出图像宽度", DataType::integer());
    port("image_height", "输出图像高度", DataType::integer());
    port("pixel_format", "输出图像像素格式", DataType::integer());
    port("mask_width", "输出掩膜宽度", DataType::integer());
    port("mask_height", "输出掩膜高度", DataType::integer());
    port("mask_pixel_format", "输出掩膜像素格式", DataType::integer());
    port("elapsed_ms", "耗时（ms）", DataType::real());
    port("module_status", "模块状态", DataType::integer());
    tool.module_status_output = key<OutputId>("module_status");
    region_geometry::declare_outputs(tool);
    tool.resources = {{key<SchemaId>("mask"), ResourceKind::Mask, false}};
    tool.region_capabilities = vision_region_capabilities();
    tool.image_formats = {mono8};
    return tool;
}

} // namespace visionpro::tools::vision
