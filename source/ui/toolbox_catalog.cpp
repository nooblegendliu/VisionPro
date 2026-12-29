#include "toolbox_catalog.hpp"
#include "module_config.hpp"

#include <QCoreApplication>
#include <QHash>

#include <algorithm>

namespace visionpro::ui {

QString display_field(const QString& declared)
{
    static const QHash<QString, QString> names{
        {"image", "图像"}, {"item", "元素"}, {"binary", "二值图"},
        {"auto_next", "自动切换"}, {"stop_at_end", "最后一张停止"}, {"show_name", "显示图像名称"},
        {"selected_only", "运行选中"}, {"filter_enabled", "字符触发过滤"}, {"trigger_text", "触发字符"},
        {"subscribe_folder", "订阅文件夹"}, {"refresh_thumbnails", "更新缩略图"}, {"folder_path", "图像路径"},
        {"trigger_flow", "触发流程执行"}, {"embed_images", "内嵌图像"}, {"output_mono8", "输出灰度图"},
        {"output_enabled", "输出使能"}, {"save_enabled", "存图使能"}, {"save_interval", "存图间隔（张）"},
        {"trigger_enabled", "触发保存"}, {"save_condition", "保存条件"}, {"pixel_mode", "像素格式"},
        {"save_original", "保存原图"}, {"save_rendered", "保存渲染图"},
        {"gray_image","灰度图像"},{"image_1","分时频闪图像 1"},{"image_2","分时频闪图像 2"},{"image_3","分时频闪图像 3"},
        {"sn","SN"},{"file_path","图像路径"},{"file_name","文件名"},{"serial","相机序列号"},
        {"module_status","模块状态"},{"sent_count","成功目标数"},{"skipped_count","跳过目标数"},{"receipt","发送回执"},{"original_path","本地原图保存路径"},{"original_name","原图名称"},
        {"rendered_path","本地渲染图保存路径"},{"rendered_name","渲染图名称"},{"big_file_path","大文件路径"},
        {"original_big_file_path","原图大文件路径"},{"rendered_big_file_path","渲染图大文件路径"},
        {"bounds","包围框"},{"centroids","质心"},{"masks","ROI 掩膜"},{"regions","有效 ROI 轮廓"},
        {"blob_centroids","Blob 质心"},{"blob_aabbs","Blob 包围框"},{"blob_boxes","Blob 旋转框"},{"blob_contours","Blob 轮廓"},
        {"points","检测点"},{"lines","检测线"},{"circles","检测圆"},
        {"frame_number","帧号"},{"camera_frame_number","相机帧号"},{"lost_frames","丢帧数"},{"lost_packets","丢包数"},
        {"acquire_failures","采集失败数"},{"elapsed_ms","运行耗时（ms）"},{"timestamp_source","时间戳来源"},
        {"device_ticks","设备时钟计数"},{"tick_frequency_hz","设备时钟频率（Hz）"},{"device_frame_number","设备原始帧号"},
        {"effective_roi", "有效区域"}, {"roi_mask", "区域掩膜"}, {"mask_image", "输出掩膜"},
        {"position", "位置"}, {"transform", "坐标变换"}, {"value", "数值"}, {"minimum", "最小值"}, {"maximum", "最大值"}, {"threshold", "阈值"}, {"passed", "通过"},
        {"count", "数量"}, {"components", "连通域"}, {"area_pixels", "像素面积"}, {"centroid", "质心"},
        {"point", "点"}, {"source", "来源"}, {"text", "文本"},
        {"record", "记录"}, {"entries", "条目"}, {"revision", "版本"},
        {"sequence", "序号"}, {"status", "状态"},
        {"frame number", "帧号"}, {"payload", "载荷"}
    };
    return names.value(declared.toLower(), declared);
}

QString camera_diagnostic_name(std::string_view output)
{
    return output == "frame_number" ? QObject::tr("采集流水号") : display_field(QString::fromUtf8(output));
}

namespace {

using Category = ToolboxCategory;

struct Tool {
    std::string_view type;
    Category category;
    const char* name;
    const char* glyph;
};

constexpr Tool tools[] = {
    {"visionpro.image.source", Category::Acquisition, "图像源", "ImageSource"},
    {"visionpro.image.output", Category::Acquisition, "输出图像", "FolderOutput"},
    {"visionpro.locate.blob_analysis", Category::Location, "Blob分析", "ScanSearch"},
    {"visionpro.image.threshold", Category::ImageProcessing, "图像二值化", "Sun"},
    {"visionpro.logic.condition_branch", Category::Logic, "条件分支", "ConditionBranch"},
    {"visionpro.logic.branch", Category::Logic, "分支模块", "Branch"},
    {"visionpro.logic.format", Category::Logic, "格式化", "Braces"},
    {"visionpro.logic.condition_detection", Category::Logic, "条件检测", "Condition"},
    {"@group", Category::Logic, "工具组", "Workflow"},
    {"@loop", Category::Logic, "循环", "RotateCcw"},
    {"visionpro.communication.send_data", Category::Communication, "发送数据", "Send"},
};

} // namespace

ToolboxEntry toolbox_entry(const core::ToolDescriptor& tool)
{
    return toolbox_entry(tool.id.text(), QString::fromStdString(tool.display_name),
        has_image_preview(tool) ? Category::ImageProcessing : Category::Logic);
}

ToolboxEntry toolbox_entry(std::string_view type, const QString& original, ToolboxCategory fallback)
{
    const auto tool = std::ranges::find(tools, type, &Tool::type);
    if (tool == std::end(tools)) {
        return {fallback, original, fallback == Category::ImageProcessing ? QStringLiteral("Sun") : QStringLiteral("Branch")};
    }
    return {tool->category, QCoreApplication::translate("WorkspaceToolbox", tool->name),
        QString::fromLatin1(tool->glyph)};
}

} // namespace visionpro::ui
