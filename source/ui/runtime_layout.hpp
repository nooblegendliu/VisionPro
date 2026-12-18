#pragma once

#include <visionpro/core/tool_registry.hpp>
#include <visionpro/workflow/run_handle.hpp>

#include <QImage>
#include <QJsonObject>
#include <QRect>
#include <QStringList>

namespace visionpro::ui::runtime {

inline constexpr int grid_size = 6;
inline constexpr int max_pages = 8;
// The first five tags are persisted in existing v1 layouts.
enum class Kind { Image, Text, Number, Judgement, Control, Execution, Product };
const QStringList& names();

struct Channel {
    Kind kind;
    QString label;
    std::optional<core::WorkflowId> flow;
    std::optional<core::NodeId> node;
    std::optional<core::OutputId> port;
    QString caption{};
    QString unit{};
    QJsonObject key() const;
};

using Channels = std::vector<Channel>;
Channels runtime_channels(const workflow::Solution&, const core::ToolRegistry&);

struct Item {
    Kind kind;
    QString title;
    int page; // 0 is the fixed bar, 1..N are canvas pages.
    QRect rect;
    std::optional<Channel> channel;
    int commands{}; // 0 both, 1 once, 2 continuous.
    std::optional<QJsonObject> unresolved{};
    bool needs_source() const { return unresolved || (!channel && kind != Kind::Text); }
    QString caption() const;
};

struct Layout {
    int pages{1};
    std::vector<Item> items;
    bool free(int page, const QRect& rect, int except = -1) const;
    bool needs_repair() const;
    int missing_sources() const;
    QByteArray encode() const;
};
std::optional<Layout> decode_layout(const QByteArray& bytes, const Channels& channels);

struct Visual {
    QString text;
    QImage image{};
    QString detail{};
    std::optional<core::InvocationKey> invocation{};
};
Visual read_visual(const Channel&, const workflow::RunHandle&);
QString count_detail(const workflow::Node&, const workflow::RunNodeProgress&, const workflow::NodeResult&);

} // namespace visionpro::ui::runtime
