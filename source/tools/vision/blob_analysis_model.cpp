#include "blob_analysis.hpp"
#include "blob_analysis_result_contract.hpp"
#include "segmentation_fields.hpp"
#include <visionpro/core/region_feature.hpp>

#include <algorithm>
#include <set>
#include <string>

namespace visionpro::tools::vision {
using namespace core;
namespace blob_analysis {
namespace {
DataType enumeration(std::string_view name, std::initializer_list<std::pair<std::string_view, std::string>> labels)
{
    std::vector<EnumMember> members;
    for (const auto& [id, label] : labels) { members.push_back({key<EnumMemberId>(id), label}); }
    return std::get<DataType>(DataType::enumeration(key<SchemaId>(std::string(tool_id) + "." + std::string(name)), 1, members));
}
DataType record(std::string_view name, std::initializer_list<std::pair<std::string_view, DataType>> fields)
{
    std::vector<FieldSchema> entries;
    for (const auto& [id, type] : fields) { entries.push_back({key<FieldId>(id), type}); }
    return std::get<DataType>(DataType::record(key<SchemaId>(std::string(tool_id) + "." + std::string(name)), 1, entries));
}
ResultTypes make_types()
{
    const auto integer = DataType::integer(), real = DataType::real(), point = DataType::point2d();
    const auto boolean = DataType::boolean(), points = DataType::list(point);
    const auto judgement = enumeration("item_judgement", {{"NotEvaluated","未评价"}, {"OK","OK"}, {"NG","NG"}});
    const auto mode = enumeration("contour_kind", {{"Unordered","无序"}, {"Ordered","有序"}});
    const auto ring = record("ring", {{"points", points}, {"closed", boolean}, {"is_hole", boolean},
        {"parent", DataType::optional(integer)}});
    const auto contours = record("contours", {{"mode", mode}, {"points", DataType::optional(points)},
        {"rings", DataType::optional(DataType::list(ring))}});
    const auto& bounds = pixel_bounds_record_type();
    const auto& box = rotated_box_record_type();
    auto item = record("item", {{"ordinal", integer}, {"component_id", integer}, {"item_status", integer},
        {"item_judgement", judgement}, {"pixel_count", integer}, {"area", real}, {"centroid", point},
        {"bounds", bounds}, {"rotated_box", box}, {"orientation_valid", boolean},
        {"major_axis_angle_deg", DataType::optional(real)}, {"perimeter", real}, {"long_axis", real},
        {"short_axis", real}, {"circularity", real}, {"rectangularity", real}, {"centroid_offset", real},
        {"axis_ratio", real}, {"gray_min", real}, {"gray_max", real}, {"gray_mean", real},
        {"gray_stddev", real}, {"contrast", real}, {"contours", DataType::optional(contours)}});
    return {judgement, mode, ring, contours, bounds, box, std::move(item)};
}

void specialize(ToolDescriptor& selected, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>)
{
    const segmentation_fields::FixedSettings settings{fixed};
    const auto method = settings.choice("threshold_method", "Single");
    segmentation_fields::specialize_roi(selected, settings, settings.choice("roi_mode", "Geometry") != "Geometry");
    std::set<std::string, std::less<>> inactive;
    if (method != "Single" && method != "Otsu") { inactive.emplace("polarity"); }
    if (method != "Single" && method != "Dual") { inactive.emplace("low_threshold"); }
    if (method != "Dual") { inactive.emplace("high_threshold"); }
    if (settings.choice("sort_key", "Area") == "ScanOrder") { inactive.emplace("sort_direction"); }
    const auto disable_range = [&](const std::string& prefix) {
        inactive.insert(prefix + "_min");
        inactive.insert(prefix + "_max");
    };
    for (const auto& feature : features) {
        const std::string name(feature.id);
        if (feature.filter && !settings.enabled(name + "_filter_enabled", feature.feature == Feature::Area)) { disable_range(name); }
        if (feature.judge && !settings.enabled("judge_" + name + "_enabled")) { disable_range("judge_" + name); }
    }
    if (!settings.enabled("judge_count_enabled")) {
        disable_range("judge_count");
        inactive.emplace("judge_count_source");
    }
    if (!settings.enabled("judge_total_area_enabled")) { disable_range("judge_total_area"); }
    std::erase_if(selected.parameters, [&](const auto& field) { return inactive.contains(field.id.text()); });
    std::erase_if(selected.outputs, [&](const auto& port) {
        const auto id = port.id.text();
        return (!settings.enabled("output_binary", true) && id.starts_with("binary_"))
            || (!settings.enabled("output_blob_image", true) && id.starts_with("blob_"));
    });
    segmentation_fields::declare_image_relations(selected);
}
} // namespace

const ResultTypes& result_types()
{
    static const ResultTypes types = make_types();
    return types;
}
} // namespace blob_analysis

DataType blob_analysis_item_type() { return blob_analysis::result_types().item; }

ToolDescriptor blob_analysis_descriptor()
{
    using namespace blob_analysis;
    const auto integer = DataType::integer(), real = DataType::real(), boolean = DataType::boolean();
    const auto image = DataType::image(), point = DataType::point2d();
    using descriptor_fields::pixels;
    auto tool = descriptor_fields::descriptor(tool_id, "Blob分析");
    const segmentation_fields::Parameters parameters{tool};
    const segmentation_fields::Parameters judgement{tool, ParameterRole::Judgement};
    const auto numeric = [&](const segmentation_fields::Parameters& group, const std::string& id,
                             std::string label, double initial, double low, double high) {
        group.add(id, std::move(label), std::get<ConfigValue>(ConfigValue::real(initial)), true).constraints.real_range = RealRange{low, high};
    };
    parameters.roi_mode("ROI 区域类型", "图形", "图像");
    tool.parameters.push_back(segmentation_fields::roi(false));
    parameters.choice("threshold_method", "阈值方式", {{"Single","单阈值"}, {"Dual","双阈值"}, {"Otsu","自动阈值"}, {"None","不进行二值化"}}, true);
    parameters.choice("polarity", "极性", {{"Dark","暗于背景"}, {"Bright","亮于背景"}});
    parameters.integer("low_threshold", "低阈值", 100, 0, 255);
    parameters.integer("high_threshold", "高阈值", 255, 0, 255);
    parameters.integer("max_results", "查找个数", 100, 1, 10000);
    parameters.integer("hole_fill_max_area", "孔洞最小面积 (px²)", 0, 0, 2147483646);
    parameters.choice("connectivity", "连通性", {{"Eight","8 连通"}, {"Four","4 连通"}});
    parameters.choice("sort_key", "排序特征", {{"Area","面积"}, {"Perimeter","周长"}, {"CentroidX","质心 X"},
        {"CentroidY","质心 Y"}, {"LongAxis","长轴"}, {"ShortAxis","短轴"}, {"Circularity","圆形度"}, {"ScanOrder","扫描顺序"}}, true);
    parameters.choice("sort_direction", "排序方式", {{"Descending","降序"}, {"Ascending","升序"}});
    parameters.choice("contour_mode", "轮廓输出", {{"None","不输出"}, {"Unordered","无序边界点"}, {"Ordered","有序闭合环"}});
    parameters.toggle("output_binary", "输出二值图", true);
    parameters.toggle("output_blob_image", "输出 Blob 图", true);
    parameters.toggle("output_mask", "输出掩膜图", false);
    parameters.toggle("output_histogram", "输出灰度直方图", false, false);
    for (const auto& f : features) {
        const std::string name(f.id), label(f.label);
        const auto interval = [&](const segmentation_fields::Parameters& fields, const std::string& prefix,
                                  const std::string& group, double initial_min) {
            numeric(fields, prefix + "_min", label + group + "下限", initial_min, f.lower, f.upper);
            numeric(fields, prefix + "_max", label + group + "上限", f.upper, f.lower, f.upper);
        };
        if (f.filter) {
            const bool area = f.feature == Feature::Area;
            parameters.toggle(name + "_filter_enabled", label + "筛选", area);
            interval(parameters, name, "筛选", area ? 1 : f.lower);
        }
        if (f.judge) {
            judgement.toggle("judge_" + name + "_enabled", label + "判断", false);
            interval(judgement, "judge_" + name, "判断", f.lower);
        }
    }
    judgement.toggle("judge_count_enabled", "数量判断", false);
    judgement.choice("judge_count_source", "判断数量", {{"Eligible","筛选后、截断前数量"}, {"Output","实际输出数量"}});
    judgement.integer("judge_count_min", "数量下限", 1, 0, 2147483646);
    judgement.integer("judge_count_max", "数量上限", 1, 0, 2147483646);
    judgement.toggle("judge_total_area_enabled", "总面积判断", false);
    numeric(judgement, "judge_total_area_min", "总面积下限 (px²)", 0, 0, 2147483646);
    numeric(judgement, "judge_total_area_max", "总面积上限 (px²)", 2147483646, 0, 2147483646);

    segmentation_fields::declare_inputs(tool, "输入图像（Mono8）", "屏蔽区");
    auto placement = descriptor_fields::input("placement", DataType::optional(DataType::transform2d()),
        {BindingSourceKind::Constant, BindingSourceKind::RunOutput, BindingSourceKind::PublicInput});
    placement.display_name = "区域变换";
    placement.required = false;
    placement.default_value = ConfigValue::none(DataType::transform2d());
    placement.binding.allow_bound_none = false;
    tool.inputs.push_back(std::move(placement));
    const auto port = [&](std::string_view id, std::string label, DataType type, ValueSemantics unit = {}) -> OutputDescriptor& {
        return tool.outputs.emplace_back(OutputDescriptor{key<OutputId>(id), std::move(label), std::move(type), unit});
    };
    port("elapsed_ms", "耗时 (ms)", real);
    port("module_status", "模块状态", integer);
    port("candidate_count", "候选数量", integer);
    port("eligible_count", "筛选后数量", integer);
    port("count", "输出数量", integer);
    port("truncated", "已截断", boolean);
    port("items", "逐体结果", DataType::list(blob_analysis_item_type())).display_items =
        {key<SchemaId>("blob_centroids"), key<SchemaId>("blob_aabbs"), key<SchemaId>("blob_boxes"), key<SchemaId>("blob_contours")};
    port("total_area", "总面积 (px²)", real);
    port("largest_area", "最大面积 (px²)", DataType::optional(real));
    port("areas", "面积数组 (px²)", DataType::list(real));
    port("centroids", "质心数组", DataType::list(point));
    port("item_statuses", "单体状态", DataType::list(integer));
    port("judgement_text", "判定", DataType::string());
    port("passed", "合格", DataType::optional(boolean));
    port("automatic_threshold", "自动阈值", DataType::optional(integer));
    port("histogram", "区域灰度直方图", DataType::optional(DataType::list(integer)));
    for (const auto& [prefix, name] : {std::pair<std::string,std::string>{"binary", "二值图"}, {"blob", "Blob 图"}, {"mask", "掩膜图"}}) {
        port(prefix + "_image", name, image, pixels);
        port(prefix + "_data", name + "数据", DataType::binary());
        port(prefix + "_width", name + "宽度", integer);
        port(prefix + "_height", name + "高度", integer);
        port(prefix + "_pixel_format", name + "像素格式", integer);
    }
    tool.outputs.push_back(segmentation_fields::roi_mask("有效区域掩膜"));
    tool.outputs.push_back(segmentation_fields::effective_roi());
    segmentation_fields::declare_region_support(tool);
    tool.module_status_output = key<OutputId>("module_status");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.execution.cancellation = ToolCancellation::Cooperative;
    tool.specialize = specialize;
    return tool;
}
} // namespace visionpro::tools::vision
