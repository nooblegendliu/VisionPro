#include "threshold.hpp"
#include "descriptor_fields.hpp"
#include "segmentation_fields.hpp"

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
    tool.parameters = {segmentation_fields::roi(true),
        std::move(threshold), fixed_parameter("mode", mode)};
    tool.parameters[1].display_name = "旧版阈值";
    tool.parameters[2].display_name = "旧版方向";
    const segmentation_fields::Parameters parameters{tool};
    parameters.add("method", "二值化类型", std::get<ConfigValue>(ConfigValue::enumeration(workflow::threshold_method_type(),
        key<EnumMemberId>("Hard")))).structural = true;
    parameters.roi_mode("ROI区域类型", "图形类型", "图像类型");
    segmentation_fields::Parameters{tool, ParameterRole::Region}.toggle("output_mask", "输出掩膜", true);
    parameters.choice("outside", "ROI外处理", {{"Black", "黑色"}, {"Original", "原图"}});
    parameters.integer("low_threshold", "低阈值", 128, 0, 255);
    parameters.integer("high_threshold", "高阈值", 255, 0, 255);
    parameters.integer("kernel_width", "滤波核宽度", 15, 1, 255);
    parameters.integer("kernel_height", "滤波核高度", 15, 1, 255);
    parameters.integer("sauvola_width", "滤波核宽度", 15, 1, 255);
    parameters.integer("sauvola_height", "滤波核高度", 15, 1, 255);
    parameters.integer("gaussian_kernel", "高斯滤波核", 5, 1, 255);
    parameters.add("sigma", "高斯标准差", std::get<ConfigValue>(ConfigValue::real(1)), true);
    parameters.choice("comparison", "比较类型", {{"GreaterEqual", "≥"}, {"LessEqual", "≤"}, {"Equal", "="}, {"NotEqual", "≠"}});
    parameters.integer("offset", "阈值偏移量", 0, -255, 255);
    parameters.add("k", "校正系数", std::get<ConfigValue>(ConfigValue::real(0.2)), true);
    parameters.add("r", "动态范围", std::get<ConfigValue>(ConfigValue::real(128)), true);
    parameters.choice("polarity", "分割类型", {{"Bright", "亮于背景"}, {"Dark", "暗于背景"}});
    tool.specialize = [](ToolDescriptor& selected, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>) {
        const segmentation_fields::FixedSettings settings{fixed};
        const auto method = settings.choice("method", "Hard");
        segmentation_fields::specialize_roi(selected, settings, method != "Legacy" && settings.choice("roi_mode", "Geometry") == "Image");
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
        if (method == "Legacy") {
            std::erase_if(selected.inputs, [](const auto& p) { return p.id.text() == "shield_source"; });
            std::erase_if(selected.outputs, [](const auto& p) {
                return p.id.text() != "binary" && p.id.text() != "roi_mask" && p.id.text() != "effective_roi";
            });
            selected.module_status_output.reset();
        }
        segmentation_fields::declare_image_relations(selected);
    };
    segmentation_fields::declare_inputs(tool, "image", "屏蔽区来源");
    tool.outputs = {output("binary", DataType::image(), pixels), segmentation_fields::effective_roi(),
        segmentation_fields::roi_mask("区域掩膜")};
    tool.outputs[0].display_name = "输出图像";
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
    segmentation_fields::declare_region_support(tool);
    return tool;
}

} // namespace visionpro::tools::vision
