#include "toolbox_catalog.hpp"
#include "module_config.hpp"
#include "workspace_appearance.hpp"

#include <QCoreApplication>
#include <QHash>
#include <QPainter>
#include <QPixmap>
#include <QPolygonF>

#include <algorithm>
#include <array>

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

struct SectionStyle {
    const char* name;
    QRgb light_ink;
    QRgb dark_ink;
};

constexpr std::array sections{
    SectionStyle{"图像采集", 0xff276290, 0xff94c8ef}, SectionStyle{"定位", 0xff137065, 0xff86d6c9},
    SectionStyle{"测量", 0xff1e6593, 0xff8fcbed}, SectionStyle{"识别", 0xff704893, 0xffcea7ec},
    SectionStyle{"缺陷检测", 0xffa14d37, 0xffeda996}, SectionStyle{"边缘学习", 0xff476f37, 0xffaed397},
    SectionStyle{"深度学习", 0xff684ba1, 0xffc0a9ee}, SectionStyle{"标定", 0xff8a561b, 0xffe5bd82},
    SectionStyle{"运算", 0xff735395, 0xffcbb2e6}, SectionStyle{"图像处理", 0xff355e9d, 0xffa3bfed},
    SectionStyle{"颜色处理", 0xff8c456b, 0xffe7a5c9}, SectionStyle{"拆分组合", 0xff276f76, 0xff97d5d9},
    SectionStyle{"图形生成", 0xff377344, 0xff9fd5a7}, SectionStyle{"逻辑工具", 0xff675196, 0xffc0aeeb},
    SectionStyle{"通信", 0xff267084, 0xff91d3e5}
};
static_assert(sections.size() == static_cast<std::size_t>(Category::Count));

enum class Glyph {
    Image, Blobs, Threshold, Range, Text, Branch, Send, Write, Group, Loop, Generic
};

struct Tool {
    std::string_view type;
    Category category;
    const char* name;
    Glyph glyph;
    const char* mark = "";
};

constexpr Tool tools[] = {
    {"visionpro.image.source", Category::Acquisition, "图像源", Glyph::Image},
    {"visionpro.image.output", Category::Acquisition, "输出图像", Glyph::Write, "图"},
    {"visionpro.locate.blob_analysis", Category::Location, "Blob分析", Glyph::Blobs},
    {"visionpro.image.threshold", Category::ImageProcessing, "图像二值化", Glyph::Threshold},
    {"visionpro.logic.branch", Category::Logic, "分支模块", Glyph::Branch},
    {"visionpro.logic.format", Category::Logic, "格式化", Glyph::Text, "Aa"},
    {"visionpro.logic.condition_detection", Category::Logic, "条件检测", Glyph::Range, "✓"},
    {"@group", Category::Logic, "工具组", Glyph::Group},
    {"@loop", Category::Logic, "循环", Glyph::Loop},
    {"visionpro.communication.send_data", Category::Communication, "发送数据", Glyph::Send},
};

void symbol(QPainter& painter, const QRectF& bounds, const char* text, int pixels)
{
    auto font = painter.font();
    font.setPixelSize(pixels);
    font.setWeight(QFont::DemiBold);
    painter.setFont(font);
    painter.drawText(bounds, Qt::AlignCenter, QString::fromUtf8(text));
}

void draw_glyph(QPainter& p, Glyph glyph, const char* mark, const QColor& ink)
{
    // All motifs use the same 32-unit canvas, stroke width and optical margins.
    switch (glyph) {
    case Glyph::Image:
        p.drawRoundedRect(QRectF(6, 8, 20, 16), 2, 2);
        p.drawEllipse(QPointF(11, 12), 1.2, 1.2);
        p.drawPolyline(QPolygonF{{7, 21}, {13, 16}, {16, 19}, {20, 14}, {25, 20}});
        break;
    case Glyph::Blobs:
        p.setBrush(ink);
        p.drawEllipse(QRectF(6, 8, 8, 10)); p.drawEllipse(QRectF(15, 15, 10, 8));
        p.drawEllipse(QRectF(19, 7, 4, 4));
        break;
    case Glyph::Threshold:
        p.drawRect(QRectF(7, 7, 18, 18));
        p.fillRect(QRectF(7, 7, 9, 18), ink);
        break;
    case Glyph::Range:
        p.drawPolyline(QPolygonF{{10, 9}, {7, 9}, {7, 23}, {10, 23}});
        p.drawPolyline(QPolygonF{{22, 9}, {25, 9}, {25, 23}, {22, 23}});
        symbol(p, QRectF(7, 9, 18, 14), mark, 9);
        break;
    case Glyph::Text:
        p.drawLine(7, 23, 25, 23);
        symbol(p, QRectF(5, 5, 22, 17), mark, 14);
        break;
    case Glyph::Branch:
        p.drawPolyline(QPolygonF{{8, 23}, {8, 16}, {16, 16}, {16, 7}});
        p.drawPolyline(QPolygonF{{16, 16}, {24, 16}, {24, 23}});
        p.drawEllipse(QPointF(16, 7), 1.6, 1.6);
        break;
    case Glyph::Send:
    case Glyph::Write: {
        // The arrow shows direction while the label identifies the transport or payload.
        p.drawLine(9, 10, 23, 10);
        if (glyph == Glyph::Send) { p.drawPolyline(QPolygonF{{19, 6}, {23, 10}, {19, 14}}); }
        else { p.drawPolyline(QPolygonF{{13, 6}, {9, 10}, {13, 14}}); }
        if (glyph == Glyph::Write) {
            p.drawRoundedRect(QRectF(6.5, 16, 19, 9), 2, 2);
        }
        symbol(p, QRectF(6, 15, 20, 11), mark, 8);
        break;
    }
    case Glyph::Group:
        p.drawRoundedRect(QRectF(6, 7, 20, 17), 2, 2);
        p.drawRect(QRectF(9, 12, 5, 5)); p.drawRect(QRectF(18, 15, 5, 5));
        p.drawLine(14, 15, 18, 17);
        break;
    case Glyph::Loop:
        p.drawArc(QRectF(7, 7, 18, 18), -30*16, 285*16);
        p.drawPolyline(QPolygonF{{20, 18}, {24, 21}, {26, 16}});
        break;
    case Glyph::Generic:
        p.drawRoundedRect(QRectF(9, 10, 14, 12), 2, 2);
        p.drawLine(5, 16, 9, 16); p.drawLine(23, 16, 27, 16);
        break;
    }
}

QIcon make_icon(Category category, Glyph glyph, const char* mark)
{
    const auto& section = sections[static_cast<std::size_t>(category)];
    const bool dark = workspace_is_dark();
    const QColor ink(dark ? section.dark_ink : section.light_ink);
    QPixmap image(96, 96);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(3, 3);
    const auto& base = workspace_colors().surface;
    const QColor background((ink.red() + 8 * base.red()) / 9, (ink.green() + 8 * base.green()) / 9,
        (ink.blue() + 8 * base.blue()) / 9);
    painter.setBrush(background);
    painter.setPen(QPen(dark ? ink.darker(175) : ink.lighter(155), 0.8));
    painter.drawRoundedRect(QRectF(1, 1, 30, 30), 6, 6);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(ink, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    draw_glyph(painter, glyph, mark, ink);
    painter.end();
    return QIcon(image);
}

} // namespace

QString toolbox_category_name(ToolboxCategory category)
{
    const auto index = static_cast<std::size_t>(category);
    return index < sections.size() ? QCoreApplication::translate("WorkspaceToolbox", sections[index].name) : QString{};
}

ToolboxEntry toolbox_entry(const core::ToolDescriptor& tool)
{
    return toolbox_entry(tool.id.text(), QString::fromStdString(tool.display_name),
        has_image_preview(tool) ? Category::ImageProcessing : Category::Logic);
}

ToolboxEntry toolbox_entry(std::string_view type, const QString& original, ToolboxCategory fallback)
{
    const auto tool = std::ranges::find(tools, type, &Tool::type);
    if (tool == std::end(tools)) {
        const auto glyph = fallback == Category::ImageProcessing ? Glyph::Image : Glyph::Generic;
        return {fallback, original, make_icon(fallback, glyph, "")};
    }
    return {tool->category, QCoreApplication::translate("WorkspaceToolbox", tool->name),
        make_icon(tool->category, tool->glyph, tool->mark)};
}

} // namespace visionpro::ui
