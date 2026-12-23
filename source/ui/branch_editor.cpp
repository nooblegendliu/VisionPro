#include "branch_editor.hpp"
#include "image_source_fields.hpp"
#include "prototype_icons.hpp"
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpressionValidator>
#include <QStyle>
#include <algorithm>
#include <map>
#include <set>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
using namespace tools::integer_branch;
namespace {
QIcon arrow(bool up)
{
    QIcon icon;
    for (auto mode : {QIcon::Normal, QIcon::Disabled}) {
        QPixmap image(32, 32);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(mode == QIcon::Normal ? QColor("#d27734") : QColor("#c7cbd1"));
        if (!up) { painter.translate(0, 32); painter.scale(1, -1); }
        painter.drawPolygon(QPolygon{{16, 2}, {29, 16}, {21, 16}, {21, 29}, {11, 29}, {11, 16}, {3, 16}});
        painter.end();
        icon.addPixmap(image, mode);
    }
    return icon;
}

bool valid_number(const QString& text, bool bit)
{
    bool valid{};
    const auto value = text.toLongLong(&valid);
    return valid && (!bit || (value >= 0 && value <= 63));
}
} // namespace

BranchEditor::BranchEditor(const Workflow& flow, const Node& node, Source source, Subscribe subscribe, QWidget* parent)
    : QWidget(parent), draft_(node)
{
    setObjectName("branchRoutes");
    setStyleSheet(R"(
        #branchRoutes QWidget { font-family:"Microsoft YaHei UI","Microsoft YaHei","Segoe UI"; }
        #branchRoutes QLabel, #branchRoutes QRadioButton { color:#454c53; font-size:13px; }
        #branchRoutes QLabel[heading=true] { color:#282c32; font-size:14px; font-weight:600; }
        #branchRoutes QRadioButton { spacing:6px; }
        #branchRoutes QRadioButton::indicator { width:14px; height:14px; border:1px solid #91979d; border-radius:8px; background:white; }
        #branchRoutes QRadioButton::indicator:checked { border-color:#d96e0b; background:qradialgradient(
            cx:0.5,cy:0.5,radius:0.5,fx:0.5,fy:0.5,stop:0 #eb7300,stop:0.56 #eb7300,stop:0.66 white,stop:1 white); }
        #branchRoutes QPushButton { background:transparent; border:0; }
        #branchRoutes #branchSource, #branchRoutes QLineEdit { background:white; color:#23272c;
            border:1px solid #c2c7cd; border-radius:3px; padding:0 6px; font-size:14px; }
        #branchRoutes #branchSource { background:#f4f5f6; font-size:13px; color:#505961; text-align:left; }
        #branchRoutes #branchSource:hover, #branchRoutes #branchSource:focus, #branchRoutes QLineEdit:focus { border-color:#d47125; }
        #branchRoutes QLineEdit[invalid=true] { background:#fff4ee; border-color:#bd351f; }
    )");
    auto* body = new QVBoxLayout(this);
    body->setContentsMargins(27, 15, 27, 12);
    body->setSpacing(0);
    const auto heading = [&](const QString& text) {
        auto* label = new QLabel(text, this);
        label->setProperty("heading", true);
        label->setFixedHeight(21);
        body->addWidget(label);
    };
    heading(tr("输入设置"));
    body->addSpacing(9);
    auto* input = new QHBoxLayout;
    input->setSpacing(0);
    auto* title = new QLabel(tr("条件输入"), this);
    title->setFixedWidth(85);
    input->addWidget(title);
    source_ = new QPushButton(this);
    source_->setObjectName("branchSource");
    source_->setAccessibleName(tr("订阅条件输入"));
    source_->setAutoDefault(false);
    source_->setFixedHeight(30);
    source_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    auto* chain = new QLabel(source_);
    chain->setPixmap(prototype_icon("Link2", QColor("#b66c38")).pixmap(16));
    chain->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* chain_layout = new QHBoxLayout(source_);
    chain_layout->setContentsMargins(0, 0, 7, 0);
    chain_layout->addWidget(chain, 0, Qt::AlignRight);
    input->addWidget(source_, 1);
    body->addLayout(input);
    const auto update_source = [this, source] {
        const auto current = source(draft_);
        source_->ensurePolished();
        source_->setText(source_->fontMetrics().elidedText(current.label, Qt::ElideRight, 188).replace("&", "&&"));
        source_->setToolTip(current.tooltip);
    };
    update_source();
    connect(source_, &QPushButton::clicked, this, [this, update_source, subscribe] {
        if (subscribe(draft_)) { changed_ = true; update_source(); }
    });
    body->addSpacing(7);
    auto* line = new QFrame(this);
    line->setFixedHeight(1);
    line->setStyleSheet("background:#d6d9df;");
    body->addWidget(line);
    body->addSpacing(15);
    heading(tr("分支参数"));
    body->addSpacing(10);
    auto* modes = new QHBoxLayout;
    modes->setContentsMargins(3, 0, 0, 0);
    modes->setSpacing(46);
    auto* value = new QRadioButton(tr("按值索引"), this);
    value->setObjectName("branchModeValue");
    bit_ = new QRadioButton(tr("按位索引"), this);
    bit_->setObjectName("branchModeBit");
    modes->addWidget(value);
    modes->addWidget(bit_);
    modes->addStretch();
    body->addLayout(modes);
    body->addSpacing(11);
    auto* grid = new QGridLayout;
    grid->setSpacing(0);
    grid->setVerticalSpacing(4);
    grid->setColumnMinimumWidth(0, 85);
    grid->setColumnStretch(1, 1);
    grid->addWidget(new QLabel(tr("分支模块"), this), 0, 0);
    auto* header = new QLabel(this);
    header->setObjectName("branchValueHeader");
    header->setIndent(20);
    grid->addWidget(header, 0, 1);
    body->addLayout(grid);
    const auto* mode = source_value(node, "mode");
    const auto decoded = mode ? decode_mode(*mode) : Result<Mode>{Mode::Value};
    if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { error_ = QString::fromStdString(issue->message); return; }
    (std::get<Mode>(decoded) == Mode::Bit ? bit_ : value)->setChecked(true);
    const auto refresh = [this, header] {
        header->setText(bit_->isChecked() ? tr("位序") : tr("条件输入值"));
        validate_fields();
    };
    connect(bit_, &QRadioButton::toggled, this, [this, refresh] { changed_ = true; refresh(); });
    refresh();

    if (const auto* settings = source_value(node, "routes")) {
        auto parsed = decode_routes(*settings);
        if (const auto* issue = std::get_if<Diagnostic>(&parsed)) { error_ = QString::fromStdString(issue->message); return; }
        routes_ = std::get<std::vector<Route>>(std::move(parsed));
    }
    std::map<ControlOutputId, std::size_t> direct;
    std::set<NodeId> destinations;
    for (const auto& link : flow.control_links) {
        if (link.source != node.id) { continue; }
        if (!destinations.insert(link.target).second) { error_ = tr("请移除重复的目标连线。"); return; }
        if (link.output && link.output == node.execution_policy.error_output) { continue; }
        const auto* target = find_node(flow, link.target);
        if (!link.output || !target || !direct.emplace(*link.output, 1 + (target - flow.nodes.data())).second) {
            error_ = tr("请检查分支的目标连线。");
            return;
        }
    }
    for (std::size_t i = 0; i < routes_.size(); ++i) {
        const auto& route = routes_[i];
        auto destination = direct.find(route.id);
        if (destination == direct.end()) { continue; } // Export-only outlets keep their slot and setting.
        const auto module = tr("模块ID:%1").arg(destination->second);
        auto* label = new QLabel(module, this);
        label->setObjectName("branchTargetId");
        auto* number = new QLineEdit(this);
        number->setObjectName("branchRouteValue");
        number->setAccessibleName(module);
        number->setFixedHeight(30);
        number->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("-?[0-9]{0,19}")), number));
        if (route.configured) { number->setText(QString::number(route.value)); }
        connect(number, &QLineEdit::textChanged, this, [this] { changed_ = true; validate_fields(); });
        const int row = static_cast<int>(rows_.size()) + 1;
        grid->addWidget(label, row, 0);
        grid->addWidget(number, row, 1);
        const auto index = rows_.size();
        for (const bool up : {true, false}) {
            auto* button = new QPushButton(this);
            button->setAutoDefault(false);
            button->setObjectName(up ? "branchUp" : "branchDown");
            button->setAccessibleName(up ? tr("上移") : tr("下移"));
            button->setFixedSize(23, 30);
            button->setIcon(arrow(up));
            button->setEnabled(up ? index > 0 : index + 1 < direct.size());
            connect(button, &QPushButton::clicked, this, [this, index, up] { move_row(index, up ? index - 1 : index + 1); });
            grid->addWidget(button, row, up ? 2 : 3);
        }
        rows_.push_back({i, module, label, number});
    }
    if (rows_.size() != direct.size()) { error_ = tr("目标连线缺少配置，请重新连接。"); }
    validate_fields();
}

void BranchEditor::move_row(std::size_t from, std::size_t to)
{
    if (to >= rows_.size()) { return; }
    auto& a = rows_[from];
    auto& b = rows_[to];
    std::swap(routes_[a.slot], routes_[b.slot]);
    std::swap(a.module, b.module);
    const auto text = a.value->text();
    a.value->setText(b.value->text());
    b.value->setText(text);
    for (const auto* row : {&a, &b}) {
        row->label->setText(row->module);
        row->value->setAccessibleName(row->module);
    }
    changed_ = true;
}

void BranchEditor::validate_fields()
{
    for (const auto& row : rows_) {
        auto* field = row.value;
        const bool invalid = !valid_number(field->text(), bit_->isChecked());
        if (invalid != field->property("invalid").toBool()) {
            field->setProperty("invalid", invalid);
            field->style()->unpolish(field);
            field->style()->polish(field);
        }
    }
}

QString BranchEditor::apply(Node& destination)
{
    if (!error_.isEmpty()) { return error_; }
    if (routes_.empty()) { return tr("请先连接目标模块。"); }
    for (const auto& row : rows_) {
        if (!valid_number(row.value->text(), bit_->isChecked())) {
            row.value->setFocus();
            row.value->selectAll();
            return bit_->isChecked() ? tr("位序须为 0 到 63。") : tr("请输入有效整数。");
        }
        routes_[row.slot].value = row.value->text().toLongLong();
        routes_[row.slot].configured = true;
    }
    if (bit_->isChecked() && std::ranges::any_of(routes_, [](const Route& r) { return r.value < 0 || r.value > 63; })) {
        return tr("公开出口的位序超出范围。");
    }
    const auto input = source_key<InputId>("value");
    if (std::ranges::find(draft_.bindings, BindingTarget{input}, &Binding::target) == draft_.bindings.end()) {
        source_->setFocus();
        return tr("请订阅条件输入。");
    }
    auto settings = encode_routes(routes_);
    if (const auto* issue = std::get_if<Diagnostic>(&settings)) { return QString::fromStdString(issue->message); }
    destination.bindings = draft_.bindings;
    set_source_value(destination, "mode", mode_value(bit_->isChecked() ? Mode::Bit : Mode::Value));
    set_source_value(destination, "routes", std::get<ConfigValue>(std::move(settings)));
    return {};
}

QWidget* BranchEditor::field(const DiagnosticLocation& location) const
{
    if (location.input) { return source_; }
    if (location.parameter && location.parameter->text() == "mode") { return bit_; }
    if (!location.path.empty()) {
        if (const auto* row = std::get_if<DiagnosticElementIndex>(&location.path.front())) {
            for (const auto& item : rows_) { if (item.slot == row->value) { return item.value; } }
        }
    }
    return rows_.empty() ? static_cast<QWidget*>(source_) : rows_.front().value;
}
} // namespace visionpro::ui
