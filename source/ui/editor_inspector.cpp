#include "editor_inspector.hpp"
#include "binding_picker.hpp"
#include "binding_result_tree.hpp"
#include "condition_editor.hpp"
#include "branch_editor.hpp"
#include "formatting_editor.hpp"
#include "send_data_editor.hpp"
#include <visionpro/workflow/named_send.hpp>
#include <QPlainTextEdit>
#include "collapsible_form.hpp"
#include "image_source_fields.hpp"
#include "image_output_settings.hpp"
#include "module_config.hpp"
#include "module_preview.hpp"
#include "image_view.hpp"
#include <QSplitter>
#include "data_type_text.hpp"
#include "toolbox_catalog.hpp"
#include "workspace_appearance.hpp"
#include "workspace_icons.hpp"
#include "workspace_style.hpp"
#include "binary_editor.hpp"
#include <visionpro/infrastructure/plc_address.hpp>
#include "camera_editor.hpp"
#include "coordinate_text.hpp"
#include "control_scene.hpp"
#include "roi_editor.hpp"
#include "run_panel.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/workflow/validation.hpp>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QPointer>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringList>
#include <QStringListModel>
#include <QTimer>
#include <QToolButton>
#include <QTabBar>
#include <QTableView>
#include <QTreeWidget>
#include <QStackedWidget>
#include <QUndoStack>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <charconv>
#include <functional>
#include <exception>
#include <limits>
#include <map>
#include <memory>

namespace visionpro::ui {
namespace {

using namespace core;
using namespace workflow;
using Check = Result<std::monostate>;
using Descriptor = std::variant<InputDescriptor, ParameterDescriptor>;
using PortId = std::variant<InputId, OutputId, ControlOutputId>;

QString qtext(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

template<SchemaIdentity Id>
QString id_text(const Id& id) { return qtext(id.text()); }

template<UuidIdentity Id>
QString short_id(const Id& id) { return qtext(id.to_string()).left(8); }

std::string utf8(const QString& text)
{
    const auto bytes = text.toUtf8();
    return {bytes.constData(), static_cast<std::size_t>(bytes.size())};
}

Diagnostic error(ErrorCode code, std::string message)
{
    return {code, Severity::Error, {}, std::move(message)};
}

void warn(QWidget* parent, const QString& message)
{
    QMessageBox::warning(parent, QObject::tr("编辑属性"), message);
}

template<class Callback>
void guarded(QWidget* parent, Callback&& callback)
{
    try { std::forward<Callback>(callback)(); }
    catch (const std::exception& failure) { warn(parent, qtext(failure.what())); }
    catch (...) { warn(parent, QStringLiteral("The editor could not complete this operation.")); }
}

template<class Callback>
QPushButton* action(QWidget* owner, QString title, const char* name, Callback callback)
{
    auto* button = new QPushButton(std::move(title), owner);
    button->setObjectName(QString::fromLatin1(name));
    QObject::connect(button, &QPushButton::clicked, owner, [owner, callback = std::move(callback)] {
        guarded(owner, callback);
    });
    return button;
}

QGroupBox* section(QVBoxLayout& parent, const QString& title)
{
    auto* group = new QGroupBox(title);
    parent.addWidget(group);
    return group;
}

void close_buttons(QDialog& dialog, QVBoxLayout& layout)
{
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout.addWidget(buttons);
}

template<class Value>
using Choices = std::vector<std::pair<QString, Value>>;

template<class Value>
std::optional<Value> choose(QWidget* parent, const QString& title, const QString& field,
    const Choices<Value>& choices, std::size_t current = 0)
{
    if (choices.empty()) {
        warn(parent, QStringLiteral("No compatible choice is available in this scope."));
        return std::nullopt;
    }
    QDialog dialog(parent);
    dialog.setWindowTitle(title);
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* picker = new QComboBox(&dialog);
    picker->setObjectName(QStringLiteral("choice"));
    for (const auto& [label, value] : choices) { picker->addItem(label); }
    picker->setCurrentIndex(static_cast<int>(current));
    form->addRow(field, picker);
    layout->addLayout(form);
    close_buttons(dialog, *layout);
    if (dialog.exec() != QDialog::Accepted || picker->currentIndex() < 0) { return std::nullopt; }
    return std::optional<Value>{std::in_place, choices[static_cast<std::size_t>(picker->currentIndex())].second};
}

Workflow* mutable_flow(Solution& solution, const WorkflowId& id)
{
    const auto found = std::ranges::find(solution.workflows, id, &Workflow::id);
    return found == solution.workflows.end() ? nullptr : &*found;
}

Node* mutable_node(Workflow& flow, const NodeId& id)
{
    const auto found = std::ranges::find(flow.nodes, id, &Node::id);
    return found == flow.nodes.end() ? nullptr : &*found;
}

const GroupConfiguration* group_at(const Workflow& flow, const std::optional<NodeId>& group)
{
    const auto* node = group ? find_node(flow, *group) : nullptr;
    return node ? std::get_if<GroupConfiguration>(&node->configuration) : nullptr;
}

std::optional<NodeId> parent_of(const Workflow& flow, const NodeId& node)
{
    const auto relation = std::ranges::find(flow.containment, node, &Containment::child);
    return relation == flow.containment.end() ? std::nullopt : std::optional<NodeId>{relation->parent};
}

struct Boundary {
    PublicInterface& interface;
    std::vector<OutputMapping>& outputs;
    std::vector<ControlOutputMapping>& controls;
    LoopConfiguration* loop{};
};

std::optional<Boundary> boundary_at(Workflow& flow, const std::optional<NodeId>& group)
{
    if (!group) { return Boundary{flow.interface, flow.outputs, flow.control_exports}; }
    auto* node = mutable_node(flow, *group);
    auto* value = node ? std::get_if<GroupConfiguration>(&node->configuration) : nullptr;
    if (!value) { return std::nullopt; }
    return Boundary{value->interface, value->outputs, value->control_exports, value->loop ? &*value->loop : nullptr};
}

std::vector<NodeId>* entries_at(Workflow& flow, const std::optional<NodeId>& group)
{
    if (!group) { return &flow.entries; }
    auto* node = mutable_node(flow, *group);
    auto* configuration = node ? std::get_if<GroupConfiguration>(&node->configuration) : nullptr;
    return configuration ? &configuration->entries : nullptr;
}

QString constant_text(const ConfigValue& value)
{
    if (const auto* boolean = value.as_bool()) { return *boolean ? QStringLiteral("true") : QStringLiteral("false"); }
    if (const auto* integer = value.as_int64()) { return QString::number(*integer); }
    if (const auto* real = value.as_float64()) { return QString::number(*real, 'g', 17); }
    if (const auto* string = value.as_string()) { return qtext(*string); }
    if (const auto* bytes = value.as_binary()) { return binary_summary(*bytes); }
    if (const auto* member = value.as_enum()) { return id_text(*member); }
    if (const auto* list = value.elements(); list && value.type().element_type()->kind() == TypeKind::String) {
        QJsonArray strings;
        for (const auto& item : *list) { strings.append(qtext(*item.as_string())); }
        return QString::fromUtf8(QJsonDocument(strings).toJson(QJsonDocument::Compact));
    }
    if (const auto* list = value.elements(); list && value.type().element_type()->kind() == TypeKind::Int64) {
        QStringList numbers;
        for (const auto& item : *list) { numbers.append(QString::number(*item.as_int64())); }
        return QStringLiteral("[") + numbers.join(QStringLiteral(", ")) + QStringLiteral("]");
    }
    if (const auto* point = value.as_point2d()) {
        return QStringLiteral("%1, %2 (%3)").arg(QString::number(point->x, 'g', 17),
            QString::number(point->y, 'g', 17), id_text(point->coordinate_frame));
    }
    if (value.type().kind() == TypeKind::Optional) {
        const auto* inner = value.optional_value();
        return inner ? constant_text(*inner) : QObject::tr("无");
    }
    return type_text(value.type());
}

QString source_text(const Solution& solution, const BindingSource& source);

QString selector_text(const Selector& selector, const Solution* solution = nullptr, std::vector<IndexSource>* indices = nullptr)
{
    QStringList parts;
    for (const auto& step : selector) {
        if (const auto* field = std::get_if<FieldSelection>(&step)) { parts.append(id_text(field->field)); }
        else if (const auto* fixed = std::get_if<ElementSelection>(&step)) { parts.append(QString::number(fixed->index)); }
        else {
            const auto& index = std::get<DynamicElementSelection>(step).source;
            if (indices) {
                indices->push_back(index);
                parts.append(QStringLiteral("@%1").arg(indices->size()));
            } else if (solution) {
                parts.append(QStringLiteral("[%1]").arg(source_text(*solution, index_binding_source(index))));
            }
        }
    }
    return parts.join(u'/');
}

struct Selection {
    DataType type;
    Selector path;
};

Result<Selection> parse_selector(DataType type, const QString& path, std::span<const IndexSource> indices = {})
{
    Selector selected;
    if (path.isEmpty()) { return Selection{std::move(type), std::move(selected)}; }
    for (const auto& part : path.split(u'/')) {
        if (type.kind() == TypeKind::Record || type.kind() == TypeKind::Point2D) {
            const auto& fields = type.selectable_fields();
            const auto field = std::ranges::find_if(fields, [&](const FieldSchema& member) {
                return id_text(member.id) == part;
            });
            if (field == fields.end()) {
                return error(ErrorCode::UnknownField, "The source type does not declare that field.");
            }
            selected.emplace_back(FieldSelection{field->id});
            type = DataType{field->type};
        } else if (type.kind() == TypeKind::List) {
            const bool dynamic = part.startsWith(u'@');
            const auto bytes = utf8(dynamic ? part.mid(1) : part);
            std::size_t index = 0;
            const auto [end, status] = std::from_chars(bytes.data(), bytes.data() + bytes.size(), index);
            if (status != std::errc{} || end != bytes.data() + bytes.size()) {
                return error(ErrorCode::InvalidSelector, "A List step requires a zero-based unsigned index.");
            }
            if (dynamic) {
                if (index == 0 || index > indices.size()) { return error(ErrorCode::InvalidSelector, "Choose a source for this index."); }
                selected.emplace_back(DynamicElementSelection{indices[index - 1]});
            } else { selected.emplace_back(ElementSelection{index}); }
            type = DataType{*type.element_type()};
        } else {
            return error(ErrorCode::InvalidSelector, "A selector can continue only through a Record, List or Point2D.");
        }
    }
    return Selection{std::move(type), std::move(selected)};
}

QString system_text(SystemField field)
{
    switch (field) {
    case SystemField::ExecutionStatus: return QObject::tr("执行状态");
    case SystemField::Judgement: return QObject::tr("检测判定");
    case SystemField::Diagnostics: return QObject::tr("诊断");
    case SystemField::Elapsed: return QObject::tr("耗时");
    }
    return {};
}

QString output_text(const std::variant<OutputId, SystemField>& output)
{
    if (const auto* id = std::get_if<OutputId>(&output)) { return id_text(*id); }
    return system_text(std::get<SystemField>(output));
}

QString reference_text(const Solution& solution, const QString& prefix, const Selector& selector)
{
    return selector.empty() ? prefix : QStringLiteral("%1 / %2").arg(prefix, selector_text(selector, &solution));
}

QString variable_label(const Solution& solution, VariableId id)
{
    const auto named = [id](const std::vector<GlobalVariableDefinition>& variables, const QString& owner) {
        const auto found = std::ranges::find(variables, id, &GlobalVariableDefinition::id);
        return found == variables.end() ? QString{} : owner + QStringLiteral(" · ") + qtext(found->name);
    };
    if (const auto label = named(solution.variables, QObject::tr("全局")); !label.isEmpty()) { return label; }
    for (const auto& flow : solution.workflows) {
        if (const auto label = named(flow.local_variables, qtext(flow.name)); !label.isEmpty()) { return label; }
        for (const auto& node : flow.nodes) {
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
                if (const auto label = named(group->local_variables, qtext(node.name)); !label.isEmpty()) { return label; }
            }
        }
    }
    return QObject::tr("变量缺失");
}

QString source_text(const Solution& solution, const BindingSource& source)
{
    return std::visit([&](const auto& value) -> QString {
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, ConfigValue>) {
            return constant_text(value);
        } else if constexpr (std::is_same_v<Value, OutputReference>) {
            const auto* flow = find_workflow(solution, value.workflow);
            const auto* producer = flow ? find_node(*flow, value.node) : nullptr;
            const auto name = producer ? qtext(producer->name) : QStringLiteral("Missing node");
            return reference_text(solution, QStringLiteral("%1 [%2] → %3").arg(name, short_id(value.node), output_text(value.output)),
                value.selector);
        } else if constexpr (std::is_same_v<Value, ScopedInputReference>) {
            auto label = id_text(value.input);
            if (const auto* flow = find_workflow(solution, value.workflow)) {
                const auto* owner = value.group ? find_node(*flow, *value.group) : nullptr;
                const auto* group = owner ? std::get_if<GroupConfiguration>(&owner->configuration) : nullptr;
                const auto* ports = group ? &group->interface.inputs : value.group ? nullptr : &flow->interface.inputs;
                if (ports) {
                    const auto input = std::ranges::find(*ports, value.input, &InputDescriptor::id);
                    if (input != ports->end() && !input->display_name.empty()) { label = qtext(input->display_name); }
                }
            }
            return reference_text(solution, (value.group ? QObject::tr("分组输入 · %1") : QObject::tr("流程输入 · %1"))
                .arg(label), value.selector);
        } else if constexpr (std::is_same_v<Value, ResourceReference>) {
            const auto found = std::ranges::find(solution.resources, value.id, &ResourceDefinition::id);
            const auto name = found == solution.resources.end() ? QStringLiteral("Missing resource") : qtext(found->name);
            return QStringLiteral("%1 [%2]").arg(name, short_id(value.id));
        } else {
            const auto name = variable_label(solution, value.variable);
            return reference_text(solution, QStringLiteral("%1 [%2]").arg(name, short_id(value.variable)), value.selector);
        }
    }, source);
}

const ToolDescriptor* metadata(const ToolRegistry& registry, const Node& node)
{
    const auto* configured = std::get_if<ToolConfiguration>(&node.configuration);
    const auto* tool = configured ? registry.find_descriptor(configured->type) : nullptr;
    return tool && tool->config_version == configured->config_version ? tool : nullptr;
}

Choices<TypedSource> outputs_in(const Workflow& flow, const ToolRegistry& registry,
    const std::optional<NodeId>& scope, const std::optional<NodeId>& exclude = std::nullopt)
{
    Choices<TypedSource> choices;
    for (const auto& node : flow.nodes) {
        if (node.id == exclude || parent_of(flow, node.id) != scope) { continue; }
        const auto prefix = QStringLiteral("%1 [%2]").arg(qtext(node.name), short_id(node.id));
        std::span<const OutputDescriptor> outputs;
        std::optional<ToolDescriptor> projected;
        if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) { outputs = group->interface.outputs; }
        else if (const auto* tool = metadata(registry, node)) {
            if (tool->specialize) { projected = specialize_tool(*tool, node); tool = &*projected; }
            outputs = tool->outputs;
        }
        for (const auto& output : outputs) {
            choices.emplace_back(QStringLiteral("%1 → %2").arg(prefix, output.display_name.empty() ? id_text(output.id) : qtext(output.display_name)),
                TypedSource{OutputReference{flow.id, node.id, output.id, {}}, output.type, output.semantics});
        }
        for (const auto field : {SystemField::ExecutionStatus, SystemField::Judgement, SystemField::Diagnostics, SystemField::Elapsed}) {
            choices.emplace_back(QStringLiteral("%1 → %2").arg(prefix, system_text(field)),
                TypedSource{OutputReference{flow.id, node.id, field, {}}, std::get<DataType>(system_field_type(field)), {}});
        }
    }
    return choices;
}

BindingSource without_selector(BindingSource source)
{
    std::visit([](auto& value) {
        if constexpr (requires { value.selector; }) { value.selector.clear(); }
    }, source);
    return source;
}

Selector source_selector(const BindingSource& source)
{
    return std::visit([](const auto& value) -> Selector {
        if constexpr (requires { value.selector; }) { return value.selector; }
        return {};
    }, source);
}

template<class Match>
bool reachable_type(const DataType& type, const Match& match)
{
    if (match(type)) { return true; }
    if (type.kind() == TypeKind::List) { return reachable_type(*type.element_type(), match); }
    return std::ranges::any_of(type.selectable_fields(), [&](const FieldSchema& field) {
        return reachable_type(field.type, match);
    });
}

std::optional<TypedSource> choose_reference(QWidget* parent, Choices<TypedSource> choices,
    const BindingSource* current, const CheckSource& validate, const PickIndex& pick_index = {}, const Solution* solution = nullptr)
{
    std::erase_if(choices, [&](const auto& choice) {
        return !reachable_type(choice.second.type, [&](const DataType& type) {
            return !std::holds_alternative<Diagnostic>(validate(source_kind(choice.second.source), type, choice.second.semantics));
        });
    });
    if (choices.empty()) {
        warn(parent, QObject::tr("没有符合要求的来源。请检查来源是否在当前作用域内、是否先于本模块执行，以及类型、单位和坐标系是否匹配。"));
        return std::nullopt;
    }

    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("选择数据来源"));
    dialog.resize(580, 480);
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* source = new QComboBox(&dialog);
    source->setObjectName(QStringLiteral("bindingSource"));
    for (const auto& [label, typed] : choices) {
        source->addItem(QStringLiteral("%1 • %2").arg(label, type_text(typed.type)));
    }
    auto* selector = new QLineEdit(&dialog);
    selector->setObjectName(QStringLiteral("bindingSelector"));
    auto* paths = new QStringListModel(selector);
    selector->setCompleter(new QCompleter(paths, selector));
    selector->setPlaceholderText(QObject::tr("例如 0/area_pixels"));
    selector->setToolTip(pick_index
        ? QObject::tr("用 / 分隔字段 ID 和从 0 开始的下标。将光标放在下标上可选择其来源。")
        : QObject::tr("用 / 分隔字段 ID 和从 0 开始的下标。点坐标字段为 x、y。"));
    auto* details = new QLabel(&dialog);
    details->setWordWrap(true);
    form->addRow(QObject::tr("来源"), source);
    form->addRow(QObject::tr("取值路径"), selector);
    std::vector<IndexSource> indices;
    auto* index_labels = new QLabel(&dialog);
    index_labels->setWordWrap(true);
    index_labels->setVisible(false);
    const auto show_indices = [&] {
        QStringList labels;
        if (solution) {
            for (std::size_t i = 0; i < indices.size(); ++i) {
                labels.append(QStringLiteral("@%1 = %2").arg(i + 1).arg(source_text(*solution, index_binding_source(indices[i]))));
            }
        }
        index_labels->setText(labels.join(u'\n'));
        index_labels->setVisible(!labels.empty());
    };
    QPushButton* index_button = nullptr;
    if (pick_index) {
        index_button = action(&dialog, QObject::tr("选择下标来源…"), "chooseIndexSource", [&] {
            auto parts = selector->text().split(u'/');
            const auto position = selector->text().left(selector->cursorPosition()).count(u'/');
            auto& part = parts[position];
            bool ok = false;
            const auto prior = part.startsWith(u'@') ? part.mid(1).toULongLong(&ok) : 0;
            const auto* existing = ok && prior > 0 && prior <= indices.size() ? &indices[prior - 1] : nullptr;
            auto selected = pick_index(&dialog, existing);
            if (!selected) { return; }
            if (existing) {
                indices[prior - 1] = std::move(*selected);
                show_indices();
                return;
            }
            indices.push_back(std::move(*selected));
            const auto token = QStringLiteral("@%1").arg(indices.size());
            (void)part.toULongLong(&ok);
            if (part.isEmpty() || ok || part.startsWith(u'@')) { part = token; }
            else { parts.insert(position + 1, token); }
            selector->setText(parts.join(u'/'));
            show_indices();
        });
        form->addRow(index_button);
    }
    form->addRow(index_labels);
    form->addRow(details);
    auto* advanced = new QWidget(&dialog);
    advanced->setLayout(form);
    advanced->hide();

    const auto show_fields = [&] {
        if (source->currentIndex() < 0) { paths->setStringList({}); details->clear(); return; }
        const auto& root = choices[static_cast<std::size_t>(source->currentIndex())].second.type;
        const auto path = selector->text();
        const auto split = path.lastIndexOf(u'/');
        const auto prefix = path.left(split + 1);
        const auto parsed = parse_selector(root, split < 0 ? QString{} : path.left(split), indices);
        QStringList suggestions;
        QStringList fields;
        if (const auto* selected = std::get_if<Selection>(&parsed)) {
            const bool list = selected->type.kind() == TypeKind::List;
            if (list) { suggestions.append(prefix + u'0'); }
            const auto& item = list ? *selected->type.element_type() : selected->type;
            for (const auto& field : item.selectable_fields()) {
                const auto name = id_text(field.id);
                suggestions.append(prefix + (list ? QStringLiteral("0/") : QString{}) + name);
                fields.append(name);
            }
        }
        paths->setStringList(suggestions);
        details->setText(fields.isEmpty() ? type_text(root)
            : QObject::tr("%1\n可用字段：%2").arg(type_text(root), fields.join(QStringLiteral(", "))));
    };
    QObject::connect(selector, &QLineEdit::textChanged, &dialog, show_fields);
    const auto show_schema = [&] {
        if (source->currentIndex() < 0) { selector->clear(); selector->setEnabled(false); return; }
        const auto& type = choices[static_cast<std::size_t>(source->currentIndex())].second.type;
        const bool composite = type.kind() == TypeKind::List || !type.selectable_fields().empty();
        selector->setEnabled(composite);
        selector->clear();
        indices.clear();
        show_indices();
        if (index_button) {
            index_button->setEnabled(reachable_type(type, [](const DataType& value) { return value.kind() == TypeKind::List; }));
        }
        if (composite) { show_fields(); }
        else { details->clear(); }
    };
    QObject::connect(source, &QComboBox::currentIndexChanged, &dialog, [&](int) { guarded(&dialog, show_schema); });
    if (current) {
        const auto base = without_selector(*current);
        const auto found = std::ranges::find_if(choices, [&](const auto& item) { return item.second.source == base; });
        if (found != choices.end()) {
            source->setCurrentIndex(static_cast<int>(found - choices.begin()));
            show_schema();
            selector->setText(selector_text(source_selector(*current), nullptr, &indices));
            show_indices();
        } else {
            if (!std::holds_alternative<ConfigValue>(*current)) { source->setCurrentIndex(-1); }
            show_schema();
        }
    } else { show_schema(); }

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto* confirm = buttons->button(QDialogButtonBox::Ok);
    std::optional<Selection> tree_selection;
    auto* tree = binding_result_tree(&dialog, choices, validate, pick_index, current,
        [&](int row, const Selector& path, const DataType* type) {
            tree_selection = type ? std::optional{Selection{*type, path}} : std::nullopt;
            confirm->setEnabled(tree_selection.has_value());
            if (row < 0) { return; }
            source->setCurrentIndex(row);
            indices.clear();
            selector->setText(selector_text(path, nullptr, &indices));
            show_indices();
        });
    layout->addWidget(tree, 1);
    if (current && !std::holds_alternative<ConfigValue>(*current) && !tree_selection) {
        auto* unavailable = new QLabel(QObject::tr("原订阅来源不可用，请检查来源、字段类型、作用域或执行顺序。"), &dialog);
        unavailable->setWordWrap(true);
        layout->addWidget(unavailable);
    }
    auto* toggle = new QPushButton(QObject::tr("高级路径…"), &dialog);
    toggle->setObjectName("advancedBindingPath");
    toggle->setCheckable(true);
    layout->addWidget(toggle, 0, Qt::AlignLeft);
    layout->addWidget(advanced);
    QObject::connect(toggle, &QPushButton::toggled, &dialog, [&](bool checked) {
        advanced->setVisible(checked);
        tree->setVisible(!checked);
        confirm->setEnabled(checked ? source->currentIndex() >= 0 : tree_selection.has_value());
        if (!checked) {
            // Changing the advanced text cannot silently commit a different selection from the tree.
            auto* view = tree->findChild<QTreeWidget*>();
            view->setCurrentItem(nullptr);
        }
    });
    QObject::connect(source, &QComboBox::currentIndexChanged, &dialog, [&](int row) {
        if (toggle->isChecked()) { confirm->setEnabled(row >= 0); }
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    std::optional<TypedSource> result;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        guarded(&dialog, [&] {
            if (source->currentIndex() < 0 || (!toggle->isChecked() && !tree_selection)) { return; }
            auto selected = choices[static_cast<std::size_t>(source->currentIndex())].second;
            auto parsed = toggle->isChecked() ? parse_selector(selected.type, selector->text(),
                pick_index ? std::span<const IndexSource>(indices) : std::span<const IndexSource>{}) : Result<Selection>{*tree_selection};
            if (const auto* failure = std::get_if<Diagnostic>(&parsed)) { warn(&dialog, qtext(failure->message)); return; }
            auto path = std::get<Selection>(std::move(parsed));
            if (const auto checked = validate(source_kind(selected.source), path.type, selected.semantics);
                const auto* failure = std::get_if<Diagnostic>(&checked)) { warn(&dialog, qtext(failure->message)); return; }
            std::visit([&](auto& value) {
                if constexpr (requires { value.selector; }) { value.selector = std::move(path.path); }
            }, selected.source);
            selected.type = std::move(path.type);
            result = std::move(selected);
            dialog.accept();
        });
    });
    layout->addWidget(buttons);
    dialog.exec();
    return result;
}

std::optional<IndexOutputReference> choose_display_source(QWidget* owner, const Workflow& flow, NodeId node,
    const ToolRegistry& registry, const std::optional<IndexOutputReference>& prior, bool string)
{
    auto choices = outputs_in(flow, registry, parent_of(flow, node));
    auto allowed = preceding_nodes(flow, node);
    allowed.insert(node);
    std::erase_if(choices, [&](const auto& item) {
        const auto& ref = std::get<OutputReference>(item.second.source);
        return !allowed.contains(ref.node) || !std::holds_alternative<OutputId>(ref.output);
    });
    const auto compatible = [string](BindingSourceKind, const DataType& type, const ValueSemantics&) -> Check {
        if (string) {
            if (type.kind() == TypeKind::String) { return std::monostate{}; }
            return error(ErrorCode::TypeMismatch, "请选择字符串结果。");
        }
        if (type.kind() == TypeKind::Int64 || type.kind() == TypeKind::Float64) { return std::monostate{}; }
        return error(ErrorCode::TypeMismatch, "请选择整数或浮点坐标。");
    };
    const std::optional<BindingSource> current = prior ? std::optional{index_binding_source(*prior)} : std::nullopt;
    const auto next = choose_reference(owner, std::move(choices), current ? &*current : nullptr, compatible);
    if (!next) { return {}; }
    return std::get<IndexOutputReference>(std::get<IndexSource>(make_index_source(next->source)));
}

std::optional<ConfigValue> constant_result(QWidget* owner, Result<ConfigValue> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) {
        warn(owner, qtext(failure->message));
        return std::nullopt;
    }
    return std::get<ConfigValue>(std::move(result));
}

Choices<CoordinateFrameDefinition> frame_choices(const Solution& solution, const ValueSemantics& semantics)
{
    Choices<CoordinateFrameDefinition> choices;
    for (const auto& frame : solution.coordinates) {
        if (semantics.coordinate_system && semantics.coordinate_system != frame.id) { continue; }
        if (semantics.unit != MeasurementUnit::Unspecified && semantics.unit != frame.unit) { continue; }
        choices.emplace_back(id_text(frame.id), frame);
    }
    return choices;
}

std::optional<ConfigValue> point_constant(QWidget* owner, const Solution& solution,
    const ValueSemantics& semantics, const ConfigValue* prior)
{
    const auto frames = frame_choices(solution, semantics);
    if (frames.empty()) {
        warn(owner, QStringLiteral("The solution has no compatible coordinate frame."));
        return std::nullopt;
    }
    QDialog dialog(owner);
    dialog.setWindowTitle(QStringLiteral("点常量"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* frame = new QComboBox(&dialog);
    auto* x = new QLineEdit(QStringLiteral("0"), &dialog);
    auto* y = new QLineEdit(QStringLiteral("0"), &dialog);
    frame->setObjectName(QStringLiteral("pointFrame"));
    x->setObjectName(QStringLiteral("pointX"));
    y->setObjectName(QStringLiteral("pointY"));
    const auto* point = prior ? prior->as_point2d() : nullptr;
    for (const auto& [name, value] : frames) {
        frame->addItem(QStringLiteral("%1 (%2)").arg(name, unit_symbol(value.unit)));
        if (point && point->coordinate_frame == value.id) { frame->setCurrentIndex(frame->count() - 1); }
    }
    if (point) {
        x->setText(QString::number(point->x, 'g', 17));
        y->setText(QString::number(point->y, 'g', 17));
    }
    form->addRow(QStringLiteral("坐标系"), frame);
    form->addRow(QStringLiteral("X"), x);
    form->addRow(QStringLiteral("Y"), y);
    layout->addLayout(form);
    close_buttons(dialog, *layout);
    if (dialog.exec() != QDialog::Accepted) { return std::nullopt; }
    bool x_ok = false;
    bool y_ok = false;
    const auto x_value = x->text().toDouble(&x_ok);
    const auto y_value = y->text().toDouble(&y_ok);
    if (!x_ok || !y_ok) {
        warn(owner, QStringLiteral("点坐标必须为数值。"));
        return std::nullopt;
    }
    const auto& selected = frames[static_cast<std::size_t>(frame->currentIndex())].second;
    return constant_result(owner, ConfigValue::point2d({selected.id, selected.unit, x_value, y_value}));
}

std::optional<ConfigValue> region_constant(QWidget* owner, const RoiEditContext& context, const ConfigValue* prior)
{
    auto region = edit_roi(owner, context, prior ? prior->as_region2d() : nullptr);
    return region ? constant_result(owner, ConfigValue::region2d(*region)) : std::nullopt;
}

std::optional<ConfigValue> edit_constant(QWidget* owner, const RoiEditContext& context, const DataType& type,
    const ConfigValue* prior, const QString& title = QStringLiteral("Constant"))
{
    if (prior && prior->type() != type) { prior = nullptr; }
    const auto initial = prior ? constant_text(*prior) : QString{};
    switch (type.kind()) {
    case TypeKind::List: {
        if (type.element_type()->kind() == TypeKind::String) {
            QInputDialog dialog(owner);
            dialog.setObjectName(QStringLiteral("stringListEditor"));
            dialog.setWindowTitle(QStringLiteral("字符串列表"));
            dialog.setLabelText(QStringLiteral("按顺序输入 JSON 字符串数组，例如 [\"width\", \"height\"]"));
            dialog.setTextValue(prior ? constant_text(*prior) : QStringLiteral("[]"));
            while (dialog.exec() == QDialog::Accepted) {
                const auto document = QJsonDocument::fromJson(dialog.textValue().toUtf8());
                const auto array = document.array();
                if (!document.isArray() || !std::all_of(array.constBegin(), array.constEnd(), [](const QJsonValue& item) { return item.isString(); })) {
                    warn(&dialog, QStringLiteral("Enter a JSON array containing only strings."));
                    continue;
                }
                std::vector<ConfigValue> elements;
                for (const auto item : array) {
                    auto value = constant_result(owner, ConfigValue::string(utf8(item.toString())));
                    if (!value) { return {}; }
                    elements.push_back(std::move(*value));
                }
                return constant_result(owner, ConfigValue::list(DataType::string(), elements));
            }
            return {};
        }
        const bool real_list = type.element_type()->kind() == TypeKind::Float64;
        if (!real_list && type.element_type()->kind() != TypeKind::Int64) {
            warn(owner, QStringLiteral("Choose a typed source for this list."));
            return std::nullopt;
        }
        QInputDialog dialog(owner);
        dialog.setObjectName(QStringLiteral("integerListEditor"));
        dialog.setWindowTitle(real_list ? QObject::tr("浮点数列表") : QStringLiteral("Integer list"));
        dialog.setLabelText(real_list ? QObject::tr("按顺序输入浮点数，以逗号分隔；空数组填 []。") : QStringLiteral("Comma-separated Int64 values in order (empty list: [])"));
        dialog.setTextValue(prior ? constant_text(*prior) : QStringLiteral("[]"));
        while (dialog.exec() == QDialog::Accepted) {
            auto text = dialog.textValue().trimmed();
            if (text.startsWith(u'[') && text.endsWith(u']')) { text = text.mid(1, text.size() - 2).trimmed(); }
            std::vector<ConfigValue> elements;
            bool valid = true;
            if (!text.isEmpty()) {
                for (const auto& token : text.split(u',')) {
                    if (real_list) {
                        const auto real = ConfigValue::real(token.trimmed().toDouble(&valid));
                        const auto* item = std::get_if<ConfigValue>(&real);
                        if (!valid || !item) { valid = false; break; }
                        elements.push_back(*item);
                        continue;
                    }
                    const auto value = token.trimmed().toLongLong(&valid);
                    if (!valid) { break; }
                    elements.push_back(ConfigValue::integer(value));
                }
            }
            if (valid) { return constant_result(owner, ConfigValue::list(*type.element_type(), elements)); }
            warn(&dialog, real_list ? QObject::tr("每一项都必须是有限浮点数。") : QStringLiteral("Each comma-separated item must be a signed 64-bit integer."));
        }
        return std::nullopt;
    }
    case TypeKind::Binary: return edit_binary(owner, prior);
    case TypeKind::Bool: {
        const Choices<bool> values{{QStringLiteral("False"), false}, {QStringLiteral("True"), true}};
        const auto value = choose(owner, QStringLiteral("Constant"), QStringLiteral("Value"), values,
            prior && *prior->as_bool() ? 1 : 0);
        return value ? std::optional<ConfigValue>{ConfigValue::boolean(*value)} : std::nullopt;
    }
    case TypeKind::Enum: {
        Choices<EnumMemberId> values;
        std::size_t current = 0;
        for (const auto& member : type.enum_members()) {
            if (prior && *prior->as_enum() == member.id) { current = values.size(); }
            values.emplace_back(QStringLiteral("%1 [%2]").arg(qtext(member.display_name), id_text(member.id)), member.id);
        }
        auto selected = choose(owner, QStringLiteral("Constant"), QStringLiteral("Member"), values, current);
        return selected ? constant_result(owner, ConfigValue::enumeration(type, *selected)) : std::nullopt;
    }
    case TypeKind::Int64:
    case TypeKind::Float64:
    case TypeKind::String: {
        bool accepted = false;
        const auto value = QInputDialog::getText(owner, title, type_text(type),
            QLineEdit::Normal, initial, &accepted);
        if (!accepted) { return std::nullopt; }
        if (type.kind() == TypeKind::String) { return constant_result(owner, ConfigValue::string(utf8(value))); }
        bool valid = false;
        if (type.kind() == TypeKind::Int64) {
            const auto integer = value.toLongLong(&valid);
            if (valid) { return ConfigValue::integer(integer); }
        } else {
            const auto real = value.toDouble(&valid);
            if (valid) { return constant_result(owner, ConfigValue::real(real)); }
        }
        warn(owner, QStringLiteral("Enter a valid %1 constant.").arg(type_text(type)));
        return std::nullopt;
    }
    case TypeKind::Optional: {
        const Choices<bool> presence{{QStringLiteral("None"), false}, {QStringLiteral("Some"), true}};
        const auto* inner = prior ? prior->optional_value() : nullptr;
        const auto present = choose(owner, QStringLiteral("Optional constant"), QStringLiteral("Presence"), presence,
            inner ? 1 : 0);
        if (!present) { return std::nullopt; }
        if (!*present) { return ConfigValue::none(*type.element_type()); }
        auto value = edit_constant(owner, context, *type.element_type(), inner);
        return value ? std::optional<ConfigValue>{ConfigValue::some(*value)} : std::nullopt;
    }
    case TypeKind::Point2D: return point_constant(owner, context.solution, context.semantics, prior);
    case TypeKind::Region2D: return region_constant(owner, context, prior);
    default:
        warn(owner, QStringLiteral("This type has no constant editor. Choose a typed source or keep the existing value."));
        return std::nullopt;
    }
}

QString kind_text(BindingSourceKind kind)
{
    switch (kind) {
    case BindingSourceKind::Constant: return QObject::tr("常量");
    case BindingSourceKind::RunOutput: return QObject::tr("节点输出");
    case BindingSourceKind::PublicInput: return QObject::tr("公开输入");
    case BindingSourceKind::Resource: return QObject::tr("资源");
    case BindingSourceKind::GlobalRead: return QObject::tr("变量（全局或局部）");
    }
    return {};
}

QString conversion_text(ConversionKind kind)
{
    switch (kind) {
    case ConversionKind::Exact: return QObject::tr("直接取值");
    case ConversionKind::WrapOptional: return QObject::tr("作为可空值使用");
    case ConversionKind::Int64ToFloat64Explicit: return QObject::tr("将整数转为浮点数（大整数可能损失精度）");
    }
    return {};
}

Check check_semantics(const ValueSemantics& source, const ValueSemantics& target)
{
    if ((source.unit != MeasurementUnit::Unspecified && target.unit != MeasurementUnit::Unspecified && source.unit != target.unit)
        || (source.coordinate_system && target.coordinate_system && source.coordinate_system != target.coordinate_system)) {
        return error(ErrorCode::CoordinateMismatch, "Source and target require compatible units and coordinate frames.");
    }
    return std::monostate{};
}

Choices<TypedSource> binding_choices(const Solution& solution, const Workflow& flow, const NodeId& node,
    const ToolRegistry& registry, BindingSourceKind kind, const BindingSource* current, const AvailabilityPolicy& availability = {})
{
    const auto scope = parent_of(flow, node);
    if (kind == BindingSourceKind::RunOutput) {
        const auto allowed = binding_producers(solution, flow, node, registry.descriptors(), availability);
        auto choices = outputs_in(flow, registry, scope, node);
        std::erase_if(choices, [&](const auto& item) { return !allowed.contains(std::get<OutputReference>(item.second.source).node); });
        return choices;
    }
    Choices<TypedSource> choices;
    if (kind == BindingSourceKind::PublicInput) {
        const auto* group = group_at(flow, scope);
        if (scope && !group) { return choices; }
        const auto& boundary = group ? group->interface : flow.interface;
        for (const auto& input : boundary.inputs) {
            choices.emplace_back(QStringLiteral("%1 [%2]").arg(input.display_name.empty() ? id_text(input.id) : qtext(input.display_name), id_text(input.id)),
                TypedSource{ScopedInputReference{flow.id, scope, input.id, {}}, input.type, input.semantics});
        }
    } else if (kind == BindingSourceKind::Resource) {
        const auto* prior = current ? std::get_if<ResourceReference>(current) : nullptr;
        for (const auto& resource : solution.resources) {
            const auto pinned = prior && resource.id == prior->id ? prior->revision : std::nullopt;
            choices.emplace_back(QStringLiteral("%1 [%2]").arg(qtext(resource.name), short_id(resource.id)),
                TypedSource{ResourceReference{resource.id, resource.kind, pinned}, DataType::resource_reference(), {}});
        }
    } else if (kind == BindingSourceKind::GlobalRead) {
        const auto* prior = current ? std::get_if<GlobalReference>(current) : nullptr;
        const auto append = [&](const auto& definitions, const QString& owner) {
            for (const auto& variable : definitions) {
                const auto pinned = prior && variable.id == prior->variable ? prior->required_revision : std::nullopt;
                choices.emplace_back(QStringLiteral("%1 · %2 [%3]").arg(owner, qtext(variable.name), short_id(variable.id)),
                    TypedSource{GlobalReference{variable.id, pinned, {}}, variable.type, {}});
            }
        };
        append(solution.variables, QObject::tr("全局"));
        append(local_variable_definitions(flow, node), scope ? QObject::tr("组局部") : QObject::tr("流程局部"));
    }
    return choices;
}

template<class ChoicesFor> PickIndex index_picker(ChoicesFor choices)
{
    return [choices](QWidget* owner, const IndexSource* prior) -> std::optional<IndexSource> {
        const auto index = prior ? std::optional{index_binding_source(*prior)} : std::nullopt;
        const auto* reference = index ? &*index : nullptr;
        auto options = choices(reference);
        std::erase_if(options, [](const auto& item) { return std::holds_alternative<ResourceReference>(item.second.source); });
        const auto selected = choose_reference(owner, std::move(options), reference,
            [](BindingSourceKind, const DataType& type, const ValueSemantics&) -> Check {
                if (type == DataType::integer()) { return std::monostate{}; }
                return error(ErrorCode::TypeMismatch, "请选择整数下标。");
            });
        if (!selected) { return {}; }
        const auto source = make_index_source(selected->source);
        if (const auto* valid = std::get_if<IndexSource>(&source)) { return *valid; }
        return {};
    };
}

template<class Target>
std::optional<BindingSource> edit_source(QWidget* owner, const RoiEditContext& context, const Target& target,
    ConversionKind conversion, const BindingSource* current, const AvailabilityPolicy& availability)
{
    Choices<BindingSourceKind> kinds;
    std::size_t previous_kind = 0;
    for (const auto kind : target.binding.allowed_sources) {
        if (target.binding.time == BindingTime::SnapshotBuild && kind != BindingSourceKind::Constant) { continue; }
        if (current && source_kind(*current) == kind) { previous_kind = kinds.size(); }
        kinds.emplace_back(kind_text(kind), kind);
    }
    const auto kind = kinds.size() == 1 ? std::optional{kinds.front().second}
        : choose(owner, QObject::tr("绑定来源类型"), QObject::tr("来源类型"), kinds, previous_kind);
    if (!kind) { return std::nullopt; }
    if (*kind != BindingSourceKind::Constant) {
        PickIndex pick_index;
        if (target.binding.allow_dynamic_index && target.binding.time == BindingTime::BeforeInvocation) {
            pick_index = index_picker([&](const BindingSource* prior) {
                Choices<TypedSource> choices;
                for (const auto allowed : target.binding.allowed_sources) {
                    if (allowed != BindingSourceKind::PublicInput && allowed != BindingSourceKind::RunOutput
                        && allowed != BindingSourceKind::GlobalRead) { continue; }
                    auto candidates = binding_choices(context.solution, *context.workflow, context.node->id,
                        context.registry, allowed, prior, availability);
                    choices.insert(choices.end(), std::make_move_iterator(candidates.begin()), std::make_move_iterator(candidates.end()));
                }
                return choices;
            });
        }
        auto source = choose_reference(owner, binding_choices(context.solution, *context.workflow, context.node->id,
            context.registry, *kind, current, availability), current,
            [&](BindingSourceKind selected, const DataType& type, const ValueSemantics& semantics) -> Check {
                const auto checked = validate_binding(target, selected, type, conversion);
                if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
                return check_semantics(semantics, target.semantics);
            }, pick_index, &context.solution);
        return source ? std::optional<BindingSource>{std::move(source->source)} : std::nullopt;
    }

    const auto& expected = target.binding.cardinality == BindingCardinality::MultipleSources
        ? *target.type.element_type() : target.type;
    auto type = expected;
    if (conversion == ConversionKind::WrapOptional && expected.kind() == TypeKind::Optional) { type = *expected.element_type(); }
    if (conversion == ConversionKind::Int64ToFloat64Explicit) { type = DataType::integer(); }
    if (const auto checked = validate_binding(target, *kind, type, conversion);
        const auto* failure = std::get_if<Diagnostic>(&checked)) {
        warn(owner, qtext(failure->message));
        return std::nullopt;
    }
    const auto* initial = current ? std::get_if<ConfigValue>(current) : nullptr;
    if (!initial && target.default_value) { initial = &*target.default_value; }
    if (!target.constraints.allowed_values.empty() && type == target.type) {
        Choices<ConfigValue> allowed;
        std::size_t index = 0;
        for (const auto& value : target.constraints.allowed_values) {
            if (initial && *initial == value) { index = allowed.size(); }
            allowed.emplace_back(constant_text(value), value);
        }
        auto value = choose(owner, QStringLiteral("Constant"), QStringLiteral("Value"), allowed, index);
        return value ? std::optional<BindingSource>{std::move(*value)} : std::nullopt;
    }
    auto value = edit_constant(owner, context, type, initial);
    return value ? std::optional<BindingSource>{std::move(*value)} : std::nullopt;
}

template<class Target>
Check check_constants(const Target& target, const Binding& binding, FieldEditor editor = FieldEditor::Automatic)
{
    std::vector<ConfigValue> values;
    for (const auto& source : binding.sources) {
        const auto* value = std::get_if<ConfigValue>(&source);
        if (!value) { return std::monostate{}; }
        if (const auto checked = validate_binding(target, BindingSourceKind::Constant, value->type(), binding.conversion);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        switch (binding.conversion) {
        case ConversionKind::Exact: values.push_back(*value); break;
        case ConversionKind::WrapOptional: values.push_back(ConfigValue::some(*value)); break;
        case ConversionKind::Int64ToFloat64Explicit:
            values.push_back(std::get<ConfigValue>(ConfigValue::real(static_cast<double>(*value->as_int64()))));
            break;
        }
    }
    const auto effective = binding.cardinality == BindingCardinality::MultipleSources
        ? ConfigValue::list(*target.type.element_type(), values) : Result<ConfigValue>{values.front()};
    if (const auto* failure = std::get_if<Diagnostic>(&effective)) { return *failure; }
    const auto configured = std::get<ConfigValue>(effective);
    if (editor == FieldEditor::OddInteger && configured.as_int64() && *configured.as_int64() % 2 == 0) {
        return error(ErrorCode::InvalidValue, "请输入奇数。");
    }
    const auto checked = [&] {
        if constexpr (std::is_same_v<Target, InputDescriptor>) { return validate_input_value(target, configured); }
        else { return validate_parameter_value(target, configured); }
    }();
    if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    return std::monostate{};
}

struct BindingEdit {
    std::optional<Binding> binding;
};

template<class Target>
std::optional<BindingEdit> subscribe(QWidget* owner, const RoiEditContext& context, const Target& target, const Binding* existing)
{
    const bool append = target.binding.cardinality == BindingCardinality::MultipleSources;
    const auto* prior = !append && existing && existing->sources.size() == 1 ? &existing->sources.front() : nullptr;
    auto availability = existing ? existing->availability : AvailabilityPolicy{};
    if (!existing && target.binding.required_absence) { availability.accepted_absence = *target.binding.required_absence; }
    const auto choices = [&](const BindingSource* current) {
        Choices<TypedSource> result;
        for (auto kind : target.binding.allowed_sources) {
            if (kind == BindingSourceKind::Constant) { continue; }
            auto options = binding_choices(context.solution, *context.workflow, context.node->id, context.registry, kind, current, availability);
            result.insert(result.end(), std::make_move_iterator(options.begin()), std::make_move_iterator(options.end()));
        }
        return result;
    };
    const auto conversions = [&](BindingSourceKind kind, const DataType& type) {
        std::vector<ConversionKind> modes;
        for (auto conversion : target.binding.allowed_conversions) {
            if (append && existing && !existing->sources.empty() && existing->conversion != conversion) { continue; }
            if (std::holds_alternative<std::monostate>(validate_binding(target, kind, type, conversion))) { modes.push_back(conversion); }
        }
        return modes;
    };
    const auto selection = choose_reference(owner, choices(prior), prior,
        [&](BindingSourceKind kind, const DataType& type, const ValueSemantics& semantics) -> Check {
            if (conversions(kind, type).empty()) { return error(ErrorCode::TypeMismatch, "来源与目标类型不兼容。"); }
            return check_semantics(semantics, target.semantics);
        }, target.binding.allow_dynamic_index ? index_picker(choices) : PickIndex{}, &context.solution);
    if (!selection) { return {}; }
    auto modes = conversions(source_kind(selection->source), selection->type);
    auto conversion = modes.front();
    if (modes.size() > 1 || conversion == ConversionKind::Int64ToFloat64Explicit) {
        Choices<ConversionKind> options;
        for (auto mode : modes) { options.emplace_back(conversion_text(mode), mode); }
        auto selected = choose(owner, QObject::tr("确认数值转换"), QObject::tr("取值方式"), options);
        if (!selected) { return {}; }
        conversion = *selected;
    }
    auto values = append && existing ? existing->sources : std::vector<BindingSource>{};
    values.push_back(selection->source);
    return BindingEdit{Binding{target.id, std::move(values), target.binding.cardinality, conversion, availability}};
}

template<class Target>
std::optional<BindingEdit> edit_binding(QWidget* owner, const RoiEditContext& context, const Target& target,
    const Binding* existing, FieldEditor editor)
{
    QDialog dialog(owner);
    dialog.setWindowTitle(QObject::tr("绑定来源 · %1").arg(qtext(target.display_name)));
    dialog.resize(500, 300);
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    form->addRow(QObject::tr("目标类型"), new QLabel(type_text(target.type), &dialog));
    auto* conversion = new QComboBox(&dialog);
    conversion->setObjectName(QStringLiteral("bindingConversion"));
    auto conversions = target.binding.allowed_conversions;
    if (existing && std::ranges::find(conversions, existing->conversion) == conversions.end()) {
        conversions.push_back(existing->conversion);
    }
    for (const auto kind : conversions) {
        conversion->addItem(conversion_text(kind));
        if (existing && kind == existing->conversion) { conversion->setCurrentIndex(conversion->count() - 1); }
    }
    form->addRow(QObject::tr("类型转换"), conversion);
    layout->addLayout(form);
    auto* sources = new QListWidget(&dialog);
    sources->setObjectName(QStringLiteral("bindingSources"));
    layout->addWidget(sources);

    auto values = existing ? existing->sources : std::vector<BindingSource>{};
    const auto availability = existing ? existing->availability : AvailabilityPolicy{};
    const auto refresh = [&](int index) {
        sources->clear();
        for (const auto& source : values) {
            sources->addItem(QStringLiteral("%1 • %2").arg(kind_text(source_kind(source)), source_text(context.solution, source)));
        }
        if (!values.empty()) { sources->setCurrentRow(std::clamp(index, 0, sources->count() - 1)); }
    };
    refresh(0);
    const auto mode = [&] { return conversions[static_cast<std::size_t>(conversion->currentIndex())]; };
    auto* edits = new QHBoxLayout;
    const auto update_source = [&](int index) {
        const auto* original = index >= 0 ? &values[static_cast<std::size_t>(index)] : nullptr;
        auto edited = edit_source(&dialog, context, target, mode(), original, availability);
        if (!edited) { return; }
        if (index < 0) {
            index = static_cast<int>(values.size());
            values.push_back(std::move(*edited));
        } else { values[static_cast<std::size_t>(index)] = std::move(*edited); }
        refresh(index);
    };
    const auto multiple = target.binding.cardinality == BindingCardinality::MultipleSources;
    edits->addWidget(action(&dialog, multiple ? QObject::tr("添加来源…") : QObject::tr("设置来源…"), "setBindingSource",
        [&] { update_source(multiple || values.empty() ? -1 : 0); }));
    if (multiple) {
        edits->addWidget(action(&dialog, QObject::tr("编辑来源…"), "editBindingSource",
            [&] { if (sources->currentRow() >= 0) { update_source(sources->currentRow()); } }));
    }
    edits->addWidget(action(&dialog, QObject::tr("移除来源"), "removeBindingSource", [&] {
        const int index = sources->currentRow();
        if (index < 0) { return; }
        values.erase(values.begin() + index);
        refresh(index);
    }));
    if (multiple) {
        const auto move = [&](int delta) {
            const auto index = sources->currentRow();
            const auto other = index + delta;
            if (index < 0 || other < 0 || other >= sources->count()) { return; }
            std::iter_swap(values.begin() + index, values.begin() + other);
            refresh(other);
        };
        edits->addWidget(action(&dialog, QStringLiteral("↑"), "earlierBindingSource", [move] { move(-1); }));
        edits->addWidget(action(&dialog, QStringLiteral("↓"), "laterBindingSource", [move] { move(1); }));
    }
    layout->addLayout(edits);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    std::optional<BindingEdit> result;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        guarded(&dialog, [&] {
            if (values.empty()) {
                result = BindingEdit{};
                dialog.accept();
                return;
            }
            Binding binding{target.id, values, target.binding.cardinality, mode(), availability};
            for (const auto checked : {validate_binding_shape(binding), check_constants(target, binding, editor)}) {
                if (const auto* failure = std::get_if<Diagnostic>(&checked)) {
                    warn(&dialog, qtext(failure->message));
                    return;
                }
            }
            result = BindingEdit{std::move(binding)};
            dialog.accept();
        });
    });
    layout->addWidget(buttons);
    dialog.exec();
    return result;
}

struct InspectorContext {
    ControlGraphModel& model;
    ControlScene& scene;
    const ToolRegistry& registry;
    QWidget* owner;
    const std::optional<ImageHandle>& preview_image;
    const EditorInspector::HashFile& hash_file;
    const bool& refresh_pending;
    const std::optional<NodeTarget>& pin;
    const EditorInspector::DeviceManager& camera_manager;
    const EditorInspector::DeviceManager& communication_manager;
    EditorInspector* inspector{};

    template<class Change>
    bool edit_flow(const WorkflowId& id, const QString& label, const Change& change) const
    {
        return scene.edit_draft(label, [&](Solution& solution) -> Check {
            auto* flow = mutable_flow(solution, id);
            return flow ? change(solution, *flow) : error(ErrorCode::UnknownTarget, "The workflow no longer exists.");
        });
    }

    template<class Change>
    bool edit_node(const WorkflowId& flow_id, const NodeId& node_id, const QString& label, const Change& change) const
    {
        return edit_flow(flow_id, label, [&](Solution& solution, Workflow& flow) -> Check {
            auto* node = mutable_node(flow, node_id);
            return node ? change(solution, flow, *node) : error(ErrorCode::UnknownTarget, "The node no longer exists.");
        });
    }
};

QString button_text(const QString& description)
{
    const auto line = description.simplified();
    return line.size() > 32 ? line.left(31) + QStringLiteral("…") : line;
}

template<class Toggle>
QCheckBox* checkbox(QWidget* owner, bool initial, const char* name, Toggle toggle)
{
    auto* field = new QCheckBox(owner);
    field->setObjectName(QString::fromLatin1(name));
    field->setChecked(initial);
    QObject::connect(field, &QCheckBox::toggled, owner, [owner, field, toggle = std::move(toggle)](bool value) {
        guarded(owner, [&] {
            if (!toggle(value)) {
                const QSignalBlocker blocked(field);
                field->setChecked(!value);
            }
        });
    });
    return field;
}

std::optional<std::string> rename(QWidget* owner, const QString& title, const QString& current)
{
    bool accepted = false;
    const auto value = QInputDialog::getText(owner, title, QStringLiteral("Display name"), QLineEdit::Normal, current, &accepted);
    if (!accepted || value == current) { return std::nullopt; }
    if (value.trimmed().isEmpty()) {
        warn(owner, QStringLiteral("Enter a display name."));
        return std::nullopt;
    }
    return utf8(value);
}

void edit_admission(const InspectorContext& context, WorkflowId id, WorkflowAdmission current)
{
    QDialog dialog(context.owner);
    dialog.setWindowTitle(QStringLiteral("流程并发设置"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* in_flight = new QLineEdit(QString::number(current.max_in_flight), &dialog);
    in_flight->setObjectName(QStringLiteral("maxInFlight"));
    in_flight->setToolTip(QStringLiteral("运行结束并完成清理后释放并发名额。"));
    auto* waiting = new QLineEdit(QString::number(current.queue_capacity), &dialog);
    waiting->setObjectName(QStringLiteral("queueCapacity"));
    waiting->setToolTip(QStringLiteral("按提交顺序等待，设为 0 时不排队。"));
    auto* overflow = new QComboBox(&dialog);
    overflow->setObjectName(QStringLiteral("admissionOverflow"));
    overflow->addItem(QStringLiteral("返回忙状态"));
    overflow->addItem(QStringLiteral("拒绝并报告原因"));
    overflow->setCurrentIndex(current.overflow == AdmissionOverflow::Busy ? 0 : 1);
    form->addRow(QStringLiteral("最大并发数"), in_flight);
    form->addRow(QStringLiteral("等待队列容量"), waiting);
    form->addRow(QStringLiteral("队列已满时"), overflow);
    layout->addLayout(form);
    close_buttons(dialog, *layout);
    while (dialog.exec() == QDialog::Accepted) {
        bool slots_ok{}, waiting_ok{};
        const auto max_in_flight = in_flight->text().toUInt(&slots_ok);
        const auto queue_capacity = waiting->text().toUInt(&waiting_ok);
        if (!slots_ok || !max_in_flight || !waiting_ok) {
            warn(&dialog, QStringLiteral("最大并发数需大于零，等待队列容量不能为负数，二者上限均为 4294967295。"));
            continue;
        }
        const WorkflowAdmission policy{max_in_flight, queue_capacity,
            overflow->currentIndex() == 0 ? AdmissionOverflow::Busy : AdmissionOverflow::Reject};
        if (policy == current) { return; }
        context.edit_flow(id, QStringLiteral("Change workflow admission"), [&](Solution&, Workflow& draft) -> Check {
            draft.admission = policy;
            return std::monostate{};
        });
        return;
    }
}

void edit_trigger(const InspectorContext& context, WorkflowId id)
{
    const auto* flow = find_workflow(context.model.draft(), id);
    if (!flow) { return; }
    const auto current = flow->trigger;
    QDialog dialog(context.owner);
    dialog.setWindowTitle(QObject::tr("流程触发 · %1").arg(qtext(flow->name)));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* mode = new QComboBox(&dialog);
    mode->setObjectName(QStringLiteral("triggerMode"));
    mode->addItems({QObject::tr("仅手动运行"), QObject::tr("外部帧"), QObject::tr("定时触发"), QObject::tr("相机帧")});
    mode->setCurrentIndex(current && current->camera ? 3 : current ? (current->mode == TriggerMode::External ? 1 : 2) : 0);
    auto* source = new QLineEdit(current ? id_text(current->source) : QString{}, &dialog);
    source->setObjectName(QStringLiteral("triggerSource"));
    auto* input = new QComboBox(&dialog);
    input->setObjectName(QStringLiteral("triggerFrameInput"));
    std::vector<InputId> frame_inputs;
    for (const auto& port : flow->interface.inputs) {
        if (port.type != DataType::integer()) { continue; }
        input->addItem(QStringLiteral("%1 (%2)").arg(qtext(port.display_name), id_text(port.id)));
        frame_inputs.push_back(port.id);
        if (current && current->frame_input == port.id) { input->setCurrentIndex(input->count() - 1); }
    }
    auto* interval = new QLineEdit(QString::number(current && current->interval_ms ? current->interval_ms : 100), &dialog);
    interval->setObjectName(QStringLiteral("triggerIntervalMs"));
    form->addRow(QObject::tr("触发方式"), mode);
    form->addRow(QObject::tr("来源 ID"), source);
    form->addRow(QObject::tr("帧号输入"), input);
    form->addRow(QObject::tr("间隔（ms）"), interval);
    layout->addLayout(form);
    auto* camera = new CameraTriggerEditor(&dialog, context.model.draft(), *flow);
    layout->addWidget(camera);
    const auto refresh = [=] {
        source->setEnabled(mode->currentIndex() != 0);
        input->setEnabled(mode->currentIndex() != 0);
        interval->setEnabled(mode->currentIndex() == 2);
        camera->setVisible(mode->currentIndex() == 3);
    };
    QObject::connect(mode, &QComboBox::currentIndexChanged, &dialog, refresh);
    refresh();
    close_buttons(dialog, *layout);
    while (dialog.exec() == QDialog::Accepted) {
        std::optional<WorkflowTrigger> trigger;
        if (mode->currentIndex()) {
            auto parsed = SchemaIdFactory::parse<SchemaId>(utf8(source->text()));
            if (const auto* failure = std::get_if<Diagnostic>(&parsed)) { warn(&dialog, qtext(failure->message)); continue; }
            if (input->currentIndex() < 0) { warn(&dialog, QObject::tr("请先在「公开输入」添加一个 Int64 帧号。")); continue; }
            const bool periodic = mode->currentIndex() == 2;
            bool valid{};
            const auto delay = interval->text().toUInt(&valid);
            if (periodic && (!valid || !delay)) { warn(&dialog, QObject::tr("请输入大于零的毫秒数。")); continue; }
            trigger.emplace(WorkflowTrigger{periodic ? TriggerMode::Continuous : TriggerMode::External,
                std::get<SchemaId>(std::move(parsed)), frame_inputs[static_cast<std::size_t>(input->currentIndex())], periodic ? delay : 0});
            if (mode->currentIndex() == 3) {
                auto selected = camera->binding();
                if (const auto* failure = std::get_if<Diagnostic>(&selected)) { warn(&dialog, qtext(failure->message)); continue; }
                trigger->camera = std::get<CameraTriggerBinding>(std::move(selected));
            }
        }
        if (trigger != current) {
            context.edit_flow(id, QStringLiteral("Change workflow trigger"), [&](Solution& solution, Workflow& draft) -> Check {
                if (trigger && trigger->camera && camera->new_device()) { solution.resources.push_back(*camera->new_device()); }
                draft.trigger = trigger;
                return std::monostate{};
            });
        }
        return;
    }
}

void workflow_properties(QVBoxLayout& panel, const InspectorContext& context, const Workflow& flow)
{
    auto* group = section(panel, QStringLiteral("流程"));
    auto* form = new QFormLayout(group);
    const auto name = qtext(flow.name);
    const auto id = flow.id;
    auto* field = action(group, button_text(name), "renameWorkflow", [context, id, name] {
        const auto updated = rename(context.owner, QStringLiteral("重命名流程"), name);
        if (!updated) { return; }
        context.edit_flow(id, QStringLiteral("重命名流程"), [&](Solution&, Workflow& draft) -> Check {
            draft.name = *updated;
            return std::monostate{};
        });
    });
    field->setToolTip(name);
    form->addRow(QStringLiteral("名称"), field);
    form->addRow(QStringLiteral("启用"), checkbox(group, flow.enabled, "workflowEnabled", [context, id](bool enabled) {
        return context.edit_flow(id, QStringLiteral("Change workflow enablement"), [&](Solution&, Workflow& draft) -> Check {
            draft.enabled = enabled;
            return std::monostate{};
        });
    }));
    const auto policy = flow.admission;
    const auto summary = QStringLiteral("并发 %1 · 等待 %2 · %3").arg(policy.max_in_flight).arg(policy.queue_capacity)
        .arg(policy.overflow == AdmissionOverflow::Busy ? QStringLiteral("返回忙状态") : QStringLiteral("拒绝"));
    form->addRow(QStringLiteral("并发设置"), action(group, summary, "editWorkflowAdmission",
        [context, id, policy] { edit_admission(context, id, policy); }));
    const auto trigger = flow.trigger ? id_text(flow.trigger->source) : QStringLiteral("仅手动");
    form->addRow(QStringLiteral("触发源"), action(group, trigger, "editWorkflowTrigger",
        [context, id] { edit_trigger(context, id); }));
}

void move_to_group(const InspectorContext& context, const WorkflowId& id, const NodeId& selected)
{
    const auto* flow = find_workflow(context.model.draft(), id);
    const auto* node = flow ? find_node(*flow, selected) : nullptr;
    if (!node) { return; }
    const auto before = parent_of(*flow, selected);
    auto choices = Choices<std::optional<NodeId>>{{QStringLiteral("Workflow root"), std::nullopt}};
    std::vector<NodeId> excluded{selected};
    if (std::holds_alternative<GroupConfiguration>(node->configuration)) {
        const auto tree = descendants(*flow, selected);
        if (const auto* failure = std::get_if<Diagnostic>(&tree)) { warn(context.owner, qtext(failure->message)); return; }
        const auto& nested = std::get<std::vector<NodeId>>(tree);
        excluded.insert(excluded.end(), nested.begin(), nested.end());
    }
    std::size_t current = 0;
    for (const auto& candidate : flow->nodes) {
        if (!std::holds_alternative<GroupConfiguration>(candidate.configuration)
            || std::ranges::find(excluded, candidate.id) != excluded.end()) { continue; }
        if (before && *before == candidate.id) { current = choices.size(); }
        choices.emplace_back(QStringLiteral("%1 [%2]").arg(qtext(candidate.name), short_id(candidate.id)), candidate.id);
    }
    const auto target = choose(context.owner, QStringLiteral("Move to Group"), QStringLiteral("Parent"), choices, current);
    if (!target || *target == before) { return; }
    const bool moved = context.edit_node(id, selected, QStringLiteral("Change Group ownership"),
        [&](Solution&, Workflow& draft, Node& moving) -> Check {
            auto* from = entries_at(draft, parent_of(draft, moving.id));
            auto* to = entries_at(draft, *target);
            if (!from || !to) { return error(ErrorCode::InvalidContainment, "The Group scope does not exist."); }
            if (std::erase(*from, moving.id)) { to->push_back(moving.id); }
            std::erase_if(draft.containment, [&](const Containment& item) { return item.child == moving.id; });
            if (*target) { draft.containment.push_back({**target, moving.id}); }
            return std::monostate{};
        });
    if (moved) { context.scene.reveal_node(selected); }
}

void edit_execution_policy(const InspectorContext& context, WorkflowId flow, NodeId node,
    const ToolDescriptor& tool, NodeExecutionPolicy current)
{
    QDialog dialog(context.owner);
    dialog.setWindowTitle(QObject::tr("高级运行设置"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* timeout = new QLineEdit(QString::number(current.timeout_ms), &dialog);
    timeout->setObjectName(QStringLiteral("nodeTimeoutMs"));
    auto* retries = new QLineEdit(QString::number(current.max_retries), &dialog);
    retries->setObjectName(QStringLiteral("nodeMaxRetries"));
    retries->setEnabled(tool.execution.retry != ToolRetry::Never || current.max_retries);
    const auto capability = tool.execution.retry == ToolRetry::ProtocolDeduplicated ? QStringLiteral("Protocol deduplication")
        : tool.execution.retry == ToolRetry::StagedState ? QObject::tr("同一帧的结果受理前可重试")
        : tool.execution.retry == ToolRetry::Idempotent ? QStringLiteral("Pure computation") : QStringLiteral("Retries disabled");
    auto* outlet = new QLineEdit(current.error_output ? id_text(*current.error_output) : QString{}, &dialog);
    outlet->setObjectName(QStringLiteral("nodeErrorOutlet"));
    form->addRow(QObject::tr("单次执行超时（毫秒，0 表示禁用）"), timeout);
    form->addRow(QObject::tr("重试能力"), new QLabel(capability, &dialog));
    form->addRow(QObject::tr("最大重试次数"), retries);
    form->addRow(QObject::tr("错误出口 ID（可选）"), outlet);
    layout->addLayout(form);
    close_buttons(dialog, *layout);
    while (dialog.exec() == QDialog::Accepted) {
        bool timeout_ok{}, retries_ok{};
        NodeExecutionPolicy next{timeout->text().toUInt(&timeout_ok), retries->text().toUInt(&retries_ok)};
        if (!timeout_ok || !retries_ok) {
            warn(&dialog, QStringLiteral("Timeout and retry limit must be unsigned 32-bit integers."));
            continue;
        }
        const auto name = outlet->text().trimmed();
        if (!name.isEmpty()) {
            auto parsed = SchemaIdFactory::parse<ControlOutputId>(utf8(name));
            if (const auto* bad = std::get_if<Diagnostic>(&parsed)) { warn(&dialog, qtext(bad->message)); continue; }
            next.error_output = std::get<ControlOutputId>(std::move(parsed));
        }
        auto checked = validate_node_execution_policy(next, tool);
        if (const auto* bad = std::get_if<Diagnostic>(&checked)) { warn(&dialog, qtext(bad->message)); continue; }
        if (current == next) { return; }
        context.edit_node(flow, node, QStringLiteral("Change node execution policy"), [&](Solution&, Workflow& scope, Node& draft) -> Check {
            if (current.error_output && current.error_output != next.error_output) {
                for (auto& link : scope.control_links) {
                    if (link.source != node || link.output != current.error_output) { continue; }
                    if (!next.error_output) { return error(ErrorCode::InvalidControlLink, "Disconnect the error outlet before removing it."); }
                    link.output = next.error_output;
                }
            }
            draft.execution_policy = next;
            return std::monostate{};
        });
        return;
    }
}

QPushButton* execution_settings_button(QWidget* owner, const InspectorContext& context,
    WorkflowId flow, NodeId node)
{
    return action(owner, QObject::tr("高级运行设置…"), "editNodeExecutionPolicy", [context, flow, node] {
        const auto* current_flow = find_workflow(context.model.draft(), flow);
        const auto* current = current_flow ? find_node(*current_flow, node) : nullptr;
        const auto* tool = current ? metadata(context.registry, *current) : nullptr;
        if (tool) { edit_execution_policy(context, flow, node, specialize_tool(*tool, *current), current->execution_policy); }
    });
}

void node_properties(QVBoxLayout& panel, const InspectorContext& context, const Workflow& flow, const Node& node,
    QVBoxLayout* settings = nullptr)
{
    auto* group = section(panel, QObject::tr("模块"));
    auto* form = new QFormLayout(group);
    const auto id = flow.id;
    const auto selected = node.id;
    const auto name = qtext(node.name);
    const auto parent = parent_of(flow, selected);
    const auto* parent_node = parent ? find_node(flow, *parent) : nullptr;
    const auto* parent_group = group_at(flow, parent);
    const auto& entries = parent_group ? parent_group->entries : flow.entries;
    const auto parent_name = parent_node ? qtext(parent_node->name) : QObject::tr("流程根层");
    auto* field = action(group, button_text(name), "renameNode", [context, id, selected, name] {
        const auto updated = rename(context.owner, QObject::tr("重命名模块"), name);
        if (!updated) { return; }
        context.edit_node(id, selected, QStringLiteral("Rename node"), [&](Solution&, Workflow&, Node& draft) -> Check {
            draft.name = *updated;
            return std::monostate{};
        });
    });
    field->setToolTip(name);
    form->addRow(QObject::tr("名称"), field);
    if (settings) {
        group = section(*settings, QObject::tr("执行与编排"));
        form = new QFormLayout(group);
    }
    if (metadata(context.registry, node)) {
        form->addRow(QObject::tr("执行策略"), execution_settings_button(group, context, id, selected));
    }
    form->addRow(QObject::tr("启用"), checkbox(group, node.enabled, "nodeEnabled", [context, id, selected](bool enabled) {
        return context.edit_node(id, selected, QStringLiteral("Change node enablement"), [&](Solution&, Workflow&, Node& draft) -> Check {
            draft.enabled = enabled;
            return std::monostate{};
        });
    }));
    const auto is_entry = std::ranges::find(entries, selected) != entries.end();
    form->addRow(QObject::tr("入口"), checkbox(group, is_entry, "nodeEntry", [context, id, selected](bool entry) {
        return context.edit_node(id, selected, QStringLiteral("Change scope entry"), [&](Solution&, Workflow& draft, Node& target) -> Check {
            auto* list = entries_at(draft, parent_of(draft, target.id));
            if (!list) { return error(ErrorCode::InvalidContainment, "The entry scope does not exist."); }
            std::erase(*list, selected);
            if (entry) { list->push_back(selected); }
            return std::monostate{};
        });
    }));
    auto* ownership = action(group, button_text(parent_name), "moveNodeToGroup", [context, id, selected] {
        move_to_group(context, id, selected);
    });
    ownership->setToolTip(QObject::tr("更改模块所属的工具组"));
    form->addRow(QObject::tr("所属层级"), ownership);
}

void write_resource_binding(Node& node, const ResourceRequirement& slot, const std::optional<ResourceReference>& resource)
{
    const auto current = std::ranges::find(node.resources, slot.slot, &NodeResourceBinding::slot);
    if (current != node.resources.end()) {
        if (resource) { current->resource = *resource; }
        else { node.resources.erase(current); }
    } else if (resource) { node.resources.push_back({slot.slot, *resource}); }
}

Check bind_roi_mask(const Solution& solution, Node& node, const ToolDescriptor* tool, const BindingTarget& target)
{
    if (!tool || !tool->region_inputs) { return std::monostate{}; }
    auto active = specialize_tool(*tool, node);
    if (!active.region_inputs) { return std::monostate{}; }
    auto& inputs = *active.region_inputs;
    if (!inputs.mask_resource || (target != BindingTarget{inputs.region}
            && (!inputs.shields || target != BindingTarget{*inputs.shields}))) {
        return std::monostate{};
    }
    const auto slot = std::ranges::find(active.resources, *inputs.mask_resource, &ResourceRequirement::slot);
    if (slot == active.resources.end()) { return error(ErrorCode::InvalidDescriptor, "ROI mask slot is not declared."); }
    // Use current defaults, but also protect shields kept for a dormant mode sharing the same slot.
    const auto& catalog = *tool->region_inputs;
    if (!inputs.shields && catalog.shields && inputs.mask_resource == catalog.mask_resource) {
        inputs.shields = catalog.shields;
        inputs.shield_resources = catalog.shield_resources;
        const auto port = std::ranges::find(tool->inputs, *catalog.shields, &InputDescriptor::id);
        if (port != tool->inputs.end()) { active.inputs.push_back(*port); }
    }
    const auto inspected = region_mask_usage(node, active);
    if (const auto* failure = std::get_if<Diagnostic>(&inspected)) { return *failure; }
    const auto& usage = std::get<RegionMaskUsage>(inspected);
    if (usage.resource) {
        if (auto checked = validate_resource_reference(*usage.resource, solution.resources); std::holds_alternative<Diagnostic>(checked)) {
            return checked;
        }
        const auto bound = std::ranges::find(node.resources, slot->slot, &NodeResourceBinding::slot);
        if (!usage.resource->revision && bound != node.resources.end() && bound->resource.id == usage.resource->id
            && bound->resource.revision) { return std::monostate{}; }
    }
    if (usage.resource || !usage.unresolved) { write_resource_binding(node, *slot, usage.resource); }
    return std::monostate{};
}

void replace_binding(Node& node, const BindingTarget& id, const std::optional<Binding>& replacement)
{
    const auto current = std::ranges::find(node.bindings, id, &Binding::target);
    if (current != node.bindings.end()) {
        if (replacement) { *current = *replacement; }
        else { node.bindings.erase(current); }
    } else if (replacement) { node.bindings.push_back(*replacement); }
}

template<class Target>
void open_binding(const InspectorContext& context, const WorkflowId& id, const NodeId& selected, const Target& target,
    bool region_only = false, bool subscribe_only = false)
{
    const auto& solution = context.model.draft();
    const auto* flow = find_workflow(solution, id);
    const auto* node = flow ? find_node(*flow, selected) : nullptr;
    if (!node) { return; }
    const auto binding_id = BindingTarget{target.id};
    const auto found = std::ranges::find(node->bindings, binding_id, &Binding::target);
    const auto* existing = found == node->bindings.end() ? nullptr : &*found;
    const auto* tool = metadata(context.registry, *node);
    auto editor = FieldEditor::Automatic;
    std::optional<RegionInputs> region_inputs;
    if constexpr (std::is_same_v<Target, ParameterDescriptor>) {
        if (tool) {
            editor = ModuleEditorRegistry::parameter(*tool, target.id).editor;
            if (tool->region_inputs && tool->region_inputs->region == target.id) {
                region_inputs = specialize_tool(*tool, *node).region_inputs;
            }
        }
    }
    auto preview_image = context.inspector ? context.inspector->roi_input(selected) : std::nullopt;
    if (!preview_image && (!context.inspector || !context.inspector->module_preview())) { preview_image = context.preview_image; }
    const RoiEditContext roi{solution, context.registry, flow, node,
        tool && tool->region_capabilities ? &*tool->region_capabilities : nullptr, target.semantics,
        preview_image ? &*preview_image : nullptr,
        region_inputs && region_inputs->mask_image,
        context.inspector ? context.inspector->roi_output(id, selected) : EditorInspector::RegionOutput{}};
    const auto apply = [context, id, selected, binding_id, tool,
                           existing = existing ? std::optional{*existing} : std::nullopt](const std::optional<BindingEdit>& edited) {
        if (!edited || (!existing && !edited->binding)) { return; }
        if (existing && edited->binding) {
            const auto& next = *edited->binding;
            if (existing->sources == next.sources && existing->cardinality == next.cardinality
                && existing->conversion == next.conversion && existing->availability.accepted_absence == next.availability.accepted_absence) {
                return;
            }
        }
        context.edit_node(id, selected, QStringLiteral("Change binding"), [&](Solution& candidate, Workflow& current_flow, Node& draft) -> Check {
            replace_binding(draft, binding_id, edited->binding);
            if (auto checked = bind_roi_mask(candidate, draft, tool, binding_id); std::holds_alternative<Diagnostic>(checked)) { return checked; }
            if (edited->binding) { return validate_edited_binding(candidate, current_flow, draft, binding_id, context.registry.descriptors()); }
            return std::monostate{};
        });
    };
    if (region_only) {
        const auto conversion = existing ? existing->conversion : ConversionKind::Exact;
        const auto* initial = existing && !existing->sources.empty() ? std::get_if<ConfigValue>(&existing->sources.front())
            : (target.default_value ? &*target.default_value : nullptr);
        const bool optional = target.type.kind() == TypeKind::Optional && conversion == ConversionKind::Exact;
        if (initial && initial->type().kind() == TypeKind::Optional) { initial = initial->optional_value(); }
        const auto* current = initial ? initial->as_region2d() : nullptr;
        const auto commit = [apply, target, conversion, optional, owner = context.owner,
            availability = existing ? existing->availability : AvailabilityPolicy{}](RegionDefinition region) {
            auto value = constant_result(owner, ConfigValue::region2d(std::move(region)));
            if (!value) { return; }
            if (optional) { value = ConfigValue::some(*value); }
            Binding binding{target.id, {std::move(*value)}, target.binding.cardinality, conversion, availability};
            for (const auto& checked : {validate_binding_shape(binding), check_constants(target, binding)}) {
                if (const auto* issue = std::get_if<Diagnostic>(&checked)) { warn(owner, qtext(issue->message)); return; }
            }
            apply(BindingEdit{std::move(binding)});
        };
        if (context.inspector && context.inspector->module_preview()) {
            context.inspector->draw_region(roi, current, commit);
        } else if (auto region = edit_roi(context.owner, roi, current)) {
            commit(std::move(*region));
        }
        return;
    }
    apply(subscribe_only ? subscribe(context.owner, roi, target, existing) : edit_binding(context.owner, roi, target, existing, editor));
}

// A form may put the editor and its actions on one row. Reserve the actual
// wrapped height, including when a splitter resize changes the available width.
class FormNote final : public QLabel {
public:
    explicit FormNote(QWidget* parent) : QLabel(parent)
    {
        setTextFormat(Qt::PlainText);
        setWordWrap(true);
        setAlignment(Qt::AlignLeft | Qt::AlignTop);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }
    void set_note(const QString& message)
    {
        setText(message);
        setMinimumHeight(message.isEmpty() ? 0 : qMax(0, heightForWidth(qMax(1, width()))));
        setVisible(!message.isEmpty());
    }
protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QLabel::resizeEvent(event);
        if (event->size().width() > 0) { setMinimumHeight(qMax(0, heightForWidth(event->size().width()))); }
    }
};

// The widget's focus proxy is the editable field; validation feedback stays in its row.
QWidget* scalar_editor(QWidget* owner, const DataType& type, const ConfigValue* initial,
    const ValueConstraints& constraints, const std::function<QString(const ConfigValue&)>& commit,
    const FieldPresentation* hint = nullptr)
{
    const auto kind = type.kind();
    if (kind != TypeKind::Bool && kind != TypeKind::Enum && kind != TypeKind::Int64
        && kind != TypeKind::Float64 && kind != TypeKind::String) { return nullptr; }
    if (kind == TypeKind::String && initial && initial->as_string()->find_first_of("\r\n") != std::string_view::npos) {
        return nullptr;
    }
    auto* container = new QWidget(owner);
    auto* column = new QVBoxLayout(container);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(1);
    auto* feedback = new FormNote(container);
    feedback->setObjectName(QStringLiteral("constantError"));
    feedback->hide();
    const auto report = [feedback](const QString& message) {
        feedback->set_note(message);
    };
    const auto submit = [container, commit, report](const ConfigValue& value) {
        if (!container->isVisible()) { return; }
        guarded(container, [&] { report(commit(value)); });
    };
    QWidget* field = nullptr;
    if (hint && hint->editor == FieldEditor::Toggle && kind == TypeKind::Bool && initial) {
        auto* check = new QCheckBox(container);
        check->setChecked(*initial->as_bool());
        QObject::connect(check, &QCheckBox::clicked, check, [submit](bool value) { submit(ConfigValue::boolean(value)); });
        field = check;
    } else if (!constraints.allowed_values.empty() || kind == TypeKind::Bool || kind == TypeKind::Enum) {
        Choices<ConfigValue> choices;
        if (!constraints.allowed_values.empty()) {
            for (const auto& value : constraints.allowed_values) { choices.emplace_back(constant_text(value), value); }
        } else if (kind == TypeKind::Bool) {
            choices = {{QObject::tr("否"), ConfigValue::boolean(false)}, {QObject::tr("是"), ConfigValue::boolean(true)}};
        } else {
            for (const auto& member : type.enum_members()) {
                if (hint && hint->legacy_choice == member.id && (!initial || *initial->as_enum() != member.id)) { continue; }
                choices.emplace_back(qtext(member.display_name), std::get<ConfigValue>(ConfigValue::enumeration(type, member.id)));
            }
        }
        auto* combo = new QComboBox(container);
        int current = -1;
        for (const auto& [label, value] : choices) {
            if (initial && *initial == value) { current = combo->count(); }
            combo->addItem(label, value.as_enum() ? id_text(*value.as_enum()) : QString{});
        }
        combo->setPlaceholderText(initial ? QObject::tr("请选择有效值") : QObject::tr("未绑定"));
        combo->setCurrentIndex(current);
        QObject::connect(combo, &QComboBox::activated, combo, [choices = std::move(choices), submit](int index) {
            submit(choices.at(static_cast<std::size_t>(index)).second);
        });
        field = combo;
    } else if (kind == TypeKind::Int64 && initial && constraints.integer_range
        && constraints.integer_range->minimum >= std::numeric_limits<int>::min()
        && constraints.integer_range->maximum <= std::numeric_limits<int>::max()
        && *initial->as_int64() >= constraints.integer_range->minimum && *initial->as_int64() <= constraints.integer_range->maximum) {
        auto* spin = new QSpinBox(container);
        spin->setRange(static_cast<int>(constraints.integer_range->minimum), static_cast<int>(constraints.integer_range->maximum));
        if (hint && hint->editor == FieldEditor::OddInteger) { spin->setSingleStep(2); }
        spin->setValue(static_cast<int>(*initial->as_int64()));
        spin->setKeyboardTracking(false);
        QObject::connect(spin, &QSpinBox::valueChanged, spin, [submit](int value) { submit(ConfigValue::integer(value)); });
        field = spin;
    } else {
        auto* line = new QLineEdit(container);
        line->setMaxLength(std::numeric_limits<int>::max());
        auto locale = line->locale();
        locale.setNumberOptions(locale.numberOptions() | QLocale::OmitGroupSeparator | QLocale::RejectGroupSeparator);
        if (initial) {
            line->setText(kind == TypeKind::Float64 ? locale.toString(*initial->as_float64(), 'g', QLocale::FloatingPointShortest)
                : kind == TypeKind::Int64 ? locale.toString(static_cast<qlonglong>(*initial->as_int64())) : constant_text(*initial));
        }
        line->setPlaceholderText(initial ? QString{} : QObject::tr("未绑定"));
        QObject::connect(line, &QLineEdit::editingFinished, line, [line, locale, kind, report, submit] {
            if (!line->isModified()) { return; }
            line->setModified(false);
            bool ok = false;
            if (kind == TypeKind::Int64) {
                const auto value = locale.toLongLong(line->text(), &ok);
                if (ok) { submit(ConfigValue::integer(value)); }
                else { report(QObject::tr("请输入有效的 64 位整数。")); }
            } else {
                const auto real = kind == TypeKind::Float64 ? locale.toDouble(line->text(), &ok) : 0.0;
                if (kind == TypeKind::Float64 && !ok) { report(QObject::tr("请输入有效的数值。")); return; }
                const auto value = kind == TypeKind::String ? ConfigValue::string(utf8(line->text())) : ConfigValue::real(real);
                if (const auto* valid = std::get_if<ConfigValue>(&value)) { submit(*valid); }
                else { report(qtext(std::get<Diagnostic>(value).message)); }
            }
        });
        field = line;
    }
    column->addWidget(field);
    column->addWidget(feedback);
    container->setFocusProxy(field);
    field->setObjectName(hint && !hint->control_name.isEmpty() ? hint->control_name : QStringLiteral("inlineConstant"));
    return container;
}

template<class Target>
QWidget* constant_field(QWidget* owner, const InspectorContext& context, const WorkflowId& flow,
    const NodeId& node, const Target& target, const Binding* binding, const FieldPresentation* hint = nullptr, bool fixed_target = false)
{
    if (target.binding.cardinality != BindingCardinality::SingleSource
        || (binding && (binding->cardinality != BindingCardinality::SingleSource || binding->sources.size() != 1))) { return nullptr; }
    const auto* initial = binding ? std::get_if<ConfigValue>(&binding->sources.front())
                                  : (target.default_value ? &*target.default_value : nullptr);
    if (binding && !initial) { return nullptr; }
    const auto conversion = binding ? binding->conversion : ConversionKind::Exact;
    const auto type = initial ? initial->type() : target.type;
    if (type != target.type && !target.constraints.allowed_values.empty()) { return nullptr; }
    if (std::holds_alternative<Diagnostic>(validate_binding(target, BindingSourceKind::Constant, type, conversion))) { return nullptr; }
    const auto expected = initial ? std::optional{*initial} : std::nullopt;
    const auto editor = hint ? hint->editor : FieldEditor::Automatic;
    const auto commit = [context, flow, node, target, expected, bound = binding != nullptr, conversion, fixed_target, editor](const ConfigValue& value) -> QString {
        // A click can follow a spin edit before the queued rebuild. Only focus-out
        // editors can submit implicitly while a stale form is being discarded.
        const bool explicit_choice = target.type.kind() == TypeKind::Enum || target.type.kind() == TypeKind::Bool;
        if ((expected && *expected == value) || (!fixed_target && context.refresh_pending && !explicit_choice)) { return {}; }
        if (!fixed_target && (context.pin ? *context.pin != NodeTarget{flow, node}
                        : (context.model.workflow_id() != flow || context.scene.selected_nodes() != std::vector<NodeId>{node}))) { return {}; }
        const auto* workflow = find_workflow(context.model.draft(), flow);
        const auto* current = workflow ? find_node(*workflow, node) : nullptr;
        if (!current) { return QObject::tr("节点已变更。"); }
        if (is_image_source(current) && target.id.text() == "folder_path" && value.as_string()
            && !value.as_string()->empty() && !QDir::isAbsolutePath(qtext(*value.as_string()))) {
            return QObject::tr("请输入绝对目录路径或 UNC 共享路径。");
        }
        const BindingTarget id{target.id};
        const auto previous = std::ranges::find(current->bindings, id, &Binding::target);
        if ((previous != current->bindings.end()) != bound || (bound && (previous->conversion != conversion
            || previous->sources.size() != 1 || previous->sources.front() != BindingSource{*expected}))) {
            return QObject::tr("绑定已变更，请重新编辑。");
        }
        const Binding next{id, {value}, BindingCardinality::SingleSource, conversion, bound ? previous->availability : AvailabilityPolicy{}};
        if (const auto checked = check_constants(target, next, editor); const auto* failure = std::get_if<Diagnostic>(&checked)) {
            if (editor == FieldEditor::OddInteger && expected && expected->as_int64() && target.constraints.integer_range) {
                const auto& range = *target.constraints.integer_range;
                return QObject::tr("请输入 %1 至 %2 的奇数。草稿仍为 %3。").arg(range.minimum).arg(range.maximum).arg(*expected->as_int64());
            }
            if (target.constraints.real_range) {
                return QObject::tr("取值范围为 %1 至 %2。").arg(target.constraints.real_range->minimum).arg(target.constraints.real_range->maximum);
            }
            if (target.constraints.integer_range) {
                return QObject::tr("取值范围为 %1 至 %2。").arg(target.constraints.integer_range->minimum).arg(target.constraints.integer_range->maximum);
            }
            if (target.type.kind() == TypeKind::String && target.constraints.max_length) {
                return QObject::tr("文本最多可用 %1 个 UTF-8 字节。").arg(*target.constraints.max_length);
            }
            return qtext(failure->message);
        }
        const bool changed = context.edit_node(flow, node, QObject::tr("修改常量"), [&](Solution& solution, Workflow&, Node& draft) -> Check {
            replace_binding(draft, id, next);
            return bind_roi_mask(solution, draft, metadata(context.registry, draft), id);
        });
        return changed ? QString{} : QObject::tr("无法保存此常量。");
    };
    return scalar_editor(owner, type, initial, target.constraints, commit, hint);
}

const ParameterDescriptor* active_parameter(const ToolDescriptor& active, const ParameterId& id)
{
    const auto field = std::ranges::find(active.parameters, id, &ParameterDescriptor::id);
    return field == active.parameters.end() ? nullptr : &*field;
}

bool can_reset(const ParameterDescriptor& field, bool batch)
{
    return !field.required && field.default_value && (!batch || field.role == ParameterRole::Algorithm);
}

// The current mode owns visible fields. Only dormant variants use the catalog's defaults.
std::vector<ParameterId> reset_fields(const ToolDescriptor& catalog, const ToolDescriptor& active,
    const std::optional<ParameterId>& single = {})
{
    std::vector<ParameterId> fields;
    for (const auto& declared : catalog.parameters) {
        if (single && declared.id != *single) { continue; }
        const auto* current = active_parameter(active, declared.id);
        if ((current || !single) && can_reset(current ? *current : declared, !single)) { fields.push_back(declared.id); }
    }
    return fields;
}

void reset_parameters(const InspectorContext& context, const WorkflowId& flow_id, const NodeId& id,
    const std::optional<ParameterId>& single = {})
{
    const auto* flow = find_workflow(context.model.draft(), flow_id);
    const auto* node = flow ? find_node(*flow, id) : nullptr;
    const auto* tool = node ? metadata(context.registry, *node) : nullptr;
    if (!tool || context.refresh_pending) { return; }
    const auto active = specialize_tool(*tool, *node);
    auto changes = reset_fields(*tool, active, single);
    std::erase_if(changes, [&](const auto& key) {
        return std::ranges::find(node->bindings, BindingTarget{key}, &Binding::target) == node->bindings.end();
    });
    // Restoring a mode can make another parameter mandatory or change its role.
    // Keep those bindings and recompute until the remaining removals are safe.
    while (tool->specialize && !changes.empty()) {
        auto candidate = *node;
        for (const auto& key : changes) { replace_binding(candidate, key, std::nullopt); }
        const auto after = specialize_tool(*tool, candidate);
        if (!std::erase_if(changes, [&](const auto& key) {
            const auto* field = active_parameter(after, key);
            return field && !can_reset(*field, !single);
        })) { break; }
    }
    if (changes.empty()) { return; }
    QStringList subscriptions;
    for (const auto& key : changes) {
        const auto binding = std::ranges::find(node->bindings, BindingTarget{key}, &Binding::target);
        if (std::ranges::any_of(binding->sources, [](const auto& source) { return !std::holds_alternative<ConfigValue>(source); })) {
            const auto* current = active_parameter(active, key);
            subscriptions.push_back(qtext((current ? current : active_parameter(*tool, key))->display_name));
        }
    }
    const int revision = context.scene.undoStack().index();
    if (!subscriptions.isEmpty() && QMessageBox::question(context.owner, QObject::tr("恢复默认值"),
            QObject::tr("将解除以下参数的订阅并恢复默认值，是否继续？\n%1").arg(subscriptions.join("、")),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) { return; }
    if (revision != context.scene.undoStack().index()) { return; }
    context.edit_node(flow_id, id, QObject::tr("恢复参数默认值"), [&](Solution& solution, Workflow& workflow, Node& draft) -> Check {
        for (const auto& target : changes) { replace_binding(draft, target, std::nullopt); }
        if (const auto& inputs = tool->region_inputs; inputs
            && std::ranges::find(changes, inputs->region) != changes.end()) {
            auto checked = bind_roi_mask(solution, draft, tool, inputs->region);
            if (std::holds_alternative<Diagnostic>(checked)) { return checked; }
        }
        const auto after = specialize_tool(*tool, draft);
        for (const auto& field : after.parameters) {
            const auto* prior = active_parameter(active, field.id);
            if (!prior || (field.required && !prior->required)) {
                auto checked = validate_edited_binding(solution, workflow, draft, field.id, context.registry.descriptors());
                if (std::holds_alternative<Diagnostic>(checked)) { return checked; }
            }
            if (std::ranges::find(changes, field.id) != changes.end()) {
                auto checked = validate_parameter_value(field, {});
                if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
            }
        }
        return std::monostate{};
    });
}

template<class Target>
void binding_row(QFormLayout& form, QWidget* owner, const InspectorContext& context,
    const Workflow& flow, const Node& node, const Target& target, const FieldPresentation* hint = nullptr)
{
    const auto binding = std::ranges::find(node.bindings, BindingTarget{target.id}, &Binding::target);
    QString summary;
    const OutputReference* output = nullptr;
    if (binding != node.bindings.end() && !binding->sources.empty()) {
        summary = source_text(context.model.draft(), binding->sources.front());
        if (binding->sources.size() > 1) { summary += QStringLiteral(" +%1").arg(binding->sources.size() - 1); }
        else { output = std::get_if<OutputReference>(&binding->sources.front()); }
    } else {
        summary = target.default_value ? QObject::tr("默认值：%1").arg(constant_text(*target.default_value)) : QObject::tr("未绑定");
    }
    const auto name = std::holds_alternative<ToolConfiguration>(node.configuration)
        ? display_field(qtext(target.display_name)) : qtext(target.display_name);
    auto* edit = action(owner, button_text(summary), "editBinding", [context, id = flow.id, node_id = node.id, target] {
        open_binding(context, id, node_id, target);
    });
    edit->setProperty("bindingTarget", id_text(target.id));
    edit->setProperty("bindingIsParameter", std::is_same_v<Target, ParameterDescriptor>);
    edit->setToolTip(QStringLiteral("%1 [%2] • %3\n%4").arg(name, id_text(target.id), type_text(target.type), summary));
    auto* row = new QHBoxLayout;
    row->setSpacing(4);
    const bool subscribable = target.binding.time == BindingTime::BeforeInvocation
        && std::ranges::any_of(target.binding.allowed_sources, [](auto kind) { return kind != BindingSourceKind::Constant; });
    if (subscribable) {
        auto* pick = action(owner, QObject::tr("订阅…"), "subscribeBinding", [context, id = flow.id, node_id = node.id, target] {
            open_binding(context, id, node_id, target, false, true);
        });
        pick->setProperty("subscriptionTarget", id_text(target.id));
        pick->setAccessibleName(QObject::tr("为%1选择数据来源").arg(name));
        pick->setToolTip(edit->toolTip());
        if (binding != node.bindings.end() && !binding->sources.empty()
            && !std::holds_alternative<ConfigValue>(binding->sources.front())) {
            const auto display = output ? output_field_label({context.model.draft(), context.registry, &flow, &node}, *output) : summary;
            pick->setText(QObject::tr("更换订阅…"));
            pick->setToolTip(display + u'\n' + edit->toolTip());
            auto* path = new QLabel(QObject::tr("%1 · %2").arg(display, type_text(target.type)), owner);
            path->setWordWrap(true);
            path->setTextFormat(Qt::PlainText);
            path->setTextInteractionFlags(Qt::TextSelectableByKeyboard | Qt::TextSelectableByMouse);
            path->setFocusPolicy(Qt::StrongFocus);
            path->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
            form.addRow(name, path);
        }
        row->addWidget(pick);
        edit->setText(QObject::tr("更多…"));
        edit->setToolTip(QObject::tr("编辑固定值、移除来源或调整绑定") + u'\n' + edit->toolTip());
    }
    row->addWidget(edit);
    const bool constant_roi = target.binding.cardinality == BindingCardinality::SingleSource
        && (target.type.kind() == TypeKind::Region2D
            || (target.type.kind() == TypeKind::Optional && target.type.element_type()->kind() == TypeKind::Region2D))
        && std::ranges::find(target.binding.allowed_sources, BindingSourceKind::Constant) != target.binding.allowed_sources.end()
        && std::ranges::find(target.binding.allowed_conversions, ConversionKind::Exact) != target.binding.allowed_conversions.end()
        && (binding == node.bindings.end() || (binding->sources.size() == 1
            && std::holds_alternative<ConfigValue>(binding->sources.front())
            && (binding->conversion == ConversionKind::Exact || binding->conversion == ConversionKind::WrapOptional)));
    if (auto* box = constant_field(owner, context, flow.id, node.id, target, binding == node.bindings.end() ? nullptr : &*binding, hint)) {
        auto* field = box->focusProxy();
        field->setProperty("bindingTarget", id_text(target.id));
        field->setProperty("bindingIsParameter", std::is_same_v<Target, ParameterDescriptor>);
        field->setAccessibleName(name);
        field->setToolTip(edit->toolTip());
        if (!subscribable) {
            edit->setText(QObject::tr("绑定来源…"));
            if (hint && target.binding.time == BindingTime::SnapshotBuild && target.default_value) { edit->hide(); }
        }
        edit->setAccessibleName(QObject::tr("%1 的绑定来源").arg(name));
        QWidget::setTabOrder(field, edit);
        row->insertWidget(0, box, 1);
    } else if (constant_roi) {
        auto* region = action(owner, QObject::tr("绘制 ROI…"), "editRegion", [context, id = flow.id, node_id = node.id, target] {
            open_binding(context, id, node_id, target, true);
        });
        region->setProperty("bindingTarget", id_text(target.id));
        region->setText(QObject::tr("绘制 ROI · %1…").arg(name));
        form.addRow(region);
    } else if (output && output->workflow == flow.id) {
        auto* locate = action(owner, QStringLiteral("↗"), "locateBindingSource", [context, source = output->node] {
            context.scene.reveal_node(source);
        });
        locate->setToolTip(QObject::tr("在画布中定位来源节点"));
        locate->setAccessibleName(locate->toolTip());
        row->addWidget(locate);
    }
    if constexpr (std::is_same_v<Target, ParameterDescriptor>) {
        if (hint && can_reset(target, false) && binding != node.bindings.end()) {
            auto* reset = action(owner, QObject::tr("重置"), "resetParameter",
                [context, id = flow.id, selected = node.id, field = target.id] {
                    reset_parameters(context, id, selected, field);
                });
            reset->setProperty("bindingTarget", id_text(target.id));
            reset->setAccessibleName(QObject::tr("重置%1").arg(name));
            reset->setToolTip(QObject::tr("恢复默认值 %1").arg(constant_text(*target.default_value)));
            row->addWidget(reset);
        }
    }
    const bool source_shown = subscribable && binding != node.bindings.end() && !binding->sources.empty()
        && !std::holds_alternative<ConfigValue>(binding->sources.front());
    // Let short actions fit in a row without forcing three platform-default button widths.
    if (hint) {
        for (int i = 0; i < row->count(); ++i) {
            if (auto* button = qobject_cast<QPushButton*>(row->itemAt(i)->widget())) {
                button->setFixedWidth(button->fontMetrics().horizontalAdvance(button->text()) + 14);
            }
        }
    }
    if (constant_roi || source_shown) { form.addRow(row); }
    else { form.addRow(name, row); }
    if (hint && !hint->help.isEmpty()) {
        auto* text = new QLabel(hint->help, owner);
        text->setWordWrap(true);
        form.addRow(text);
    }
}

bool file_resource_kind(ResourceKind kind)
{
    return kind == ResourceKind::Image || kind == ResourceKind::Mask || kind == ResourceKind::Template
        || kind == ResourceKind::Calibration || kind == ResourceKind::Binary;
}

void select_resource(const InspectorContext& context, const WorkflowId& id, const NodeId& selected,
    const ResourceRequirement& slot)
{
    const auto& solution = context.model.draft();
    const auto* flow = find_workflow(solution, id);
    const auto* node = flow ? find_node(*flow, selected) : nullptr;
    if (!node) { return; }
    const auto found = std::ranges::find(node->resources, slot.slot, &NodeResourceBinding::slot);
    const auto old = found == node->resources.end() ? std::nullopt : std::optional{found->resource};
    const bool camera = is_image_source(node) && slot.kind == ResourceKind::Device;
    Choices<std::optional<ResourceReference>> choices{{QStringLiteral("Unbound"), std::nullopt}};
    std::size_t current = 0;
    for (const auto& resource : solution.resources) {
        if (resource.kind != slot.kind || (camera && !is_camera_device(resource))) { continue; }
        auto pin = old && old->id == resource.id ? old->revision : std::nullopt;
        if ((slot.kind == ResourceKind::Calibration || slot.kind == ResourceKind::Template) && !pin) {
            if (const auto* file = std::get_if<ManagedResource>(&resource.location)) { pin = file->revision; }
            if (const auto* file = std::get_if<ExternalFileResource>(&resource.location)) { pin = file->revision; }
        }
        ResourceReference ref{resource.id, resource.kind, pin};
        if (old && old->id == resource.id) { current = choices.size(); }
        auto label = QStringLiteral("%1 [%2]").arg(qtext(resource.name), short_id(resource.id));
        choices.emplace_back(std::move(label), ref);
    }
    auto choice = choose(context.owner, QStringLiteral("Choose resource"), QStringLiteral("Resource"), choices, current);
    if (!choice || *choice == old) { return; }
    context.edit_node(id, selected, QStringLiteral("Change resource binding"), [&](Solution&, Workflow&, Node& draft) -> Check {
        write_resource_binding(draft, slot, *choice);
        return std::monostate{};
    });
}

void select_external_file(const InspectorContext& context, const WorkflowId& id, const NodeId& selected,
    const ResourceRequirement& slot)
{
    const auto path = QFileDialog::getOpenFileName(context.owner, QStringLiteral("Choose external resource"));
    if (path.isEmpty()) { return; }
    const auto apply = [context, owner = QPointer(context.owner), id, selected, slot, file = QFileInfo(path)](std::optional<std::string> digest) {
        if (!owner) { return; }
        context.edit_node(id, selected, QStringLiteral("Choose external file"), [&](Solution& solution, Workflow&, Node& draft) -> Check {
            auto created = IdFactory::generate<ResourceId>();
            if (const auto* failure = std::get_if<Diagnostic>(&created)) { return *failure; }
            const auto resource = std::get<ResourceId>(created);
            const auto policy = digest ? ResourceReadPolicy::SnapshotLocked : ResourceReadPolicy::PerInvocation;
            const auto revision = digest ? std::optional<std::uint64_t>{1} : std::nullopt;
            solution.resources.push_back({resource, utf8(file.fileName()), slot.kind,
                ExternalFileResource{{PathBase::Absolute, utf8(file.absoluteFilePath()), {}}, policy, digest, revision}});
            write_resource_binding(draft, slot, ResourceReference{resource, slot.kind, revision});
            return std::monostate{};
        });
    };
    if (slot.kind == ResourceKind::Calibration || slot.kind == ResourceKind::Template) {
        if (context.hash_file) { context.hash_file(path, apply); }
    } else { apply(std::nullopt); }
}

std::optional<ResourceId> bound_device(const ControlGraphModel& model, WorkflowId workflow, NodeId node, SchemaId slot)
{
    const auto* flow = find_workflow(model.draft(), workflow);
    const auto* target = flow ? find_node(*flow, node) : nullptr;
    if (!target) { return {}; }
    const auto binding = std::ranges::find(target->resources, slot, &NodeResourceBinding::slot);
    return binding == target->resources.end() ? std::nullopt : std::optional{binding->resource.id};
}

void resource_row(QFormLayout& form, QWidget* owner, const InspectorContext& context, const Workflow& flow,
    const Node& node, const ResourceRequirement& slot, const QString& row_label = {})
{
    const auto bound = std::ranges::find(node.resources, slot.slot, &NodeResourceBinding::slot);
    auto summary = bound == node.resources.end() ? QObject::tr("未绑定")
        : source_text(context.model.draft(), bound->resource);
    auto* row = new QHBoxLayout;
    const bool source_camera = is_image_source(&node) && slot.kind == ResourceKind::Device;
    if (source_camera) {
        auto* cameras = new QComboBox(owner);
        cameras->setObjectName(QStringLiteral("selectNodeResource"));
        cameras->setAccessibleName(QObject::tr("关联相机"));
        cameras->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        cameras->setMinimumContentsLength(8);
        cameras->addItem(QObject::tr("未关联"));
        const auto& resources = context.model.draft().resources;
        for (const auto& resource : resources) {
            if (!is_camera_device(resource)) { continue; }
            const auto label = qtext(resource.name);
            const auto id = qtext(resource.id.to_string());
            const bool duplicate = std::ranges::any_of(resources, [&](const auto& other) {
                return other.id != resource.id && other.name == resource.name && is_camera_device(other);
            });
            cameras->addItem(duplicate ? QStringLiteral("%1 [%2]").arg(label, short_id(resource.id)) : label, id);
            cameras->setItemData(cameras->count() - 1, QStringLiteral("%1\n%2").arg(label, id), Qt::ToolTipRole);
        }
        if (bound != node.resources.end()) {
            const auto id = qtext(bound->resource.id.to_string());
            if (cameras->findData(id) < 0) { cameras->addItem(QObject::tr("相机不可用 [%1]").arg(short_id(bound->resource.id)), id); }
            cameras->setCurrentIndex(cameras->findData(id));
        }
        cameras->setToolTip(cameras->currentText());
        QObject::connect(cameras, &QComboBox::activated, owner, [cameras, context, flow_id = flow.id, node_id = node.id, slot, previous = cameras->currentIndex()](int index) {
            if (index == previous) { return; }
            const auto id = cameras->itemData(index).toString();
            guarded(context.owner, [&] {
                context.edit_node(flow_id, node_id, QObject::tr("关联相机"), [&](Solution& solution, Workflow&, Node& draft) -> Check {
                    std::optional<ResourceReference> ref;
                    if (!id.isEmpty()) {
                        const auto found = std::ranges::find_if(solution.resources, [&](const auto& r) {
                            return qtext(r.id.to_string()) == id && is_camera_device(r);
                        });
                        if (found == solution.resources.end()) { return error(ErrorCode::UnknownTarget, "Camera resource is unavailable."); }
                        ref = ResourceReference{found->id, ResourceKind::Device, {}};
                    }
                    write_resource_binding(draft, slot, ref);
                    return std::monostate{};
                });
            });
        });
        row->addWidget(cameras, 1);
    } else {
        auto* edit = action(owner, button_text(summary), "selectNodeResource", [context, id = flow.id, selected = node.id, slot] {
            select_resource(context, id, selected, slot);
        });
        edit->setToolTip(summary);
        row->addWidget(edit, 1);
    }
    const bool locked_file = slot.kind == ResourceKind::Calibration || slot.kind == ResourceKind::Template;
    if (slot.kind == ResourceKind::OutputPath) {
        auto* choose = action(owner, QObject::tr("选择目录…"), "chooseImageOutputDirectory",
            [context,id=flow.id,selected=node.id,slot] {
                const auto path = QFileDialog::getExistingDirectory(context.owner, QObject::tr("选择存图目录"));
                if (path.isEmpty()) { return; }
                const ResourcePath selected_path{PathBase::Absolute, utf8(QDir::fromNativeSeparators(path)), {}};
                context.edit_node(id,selected,QObject::tr("配置存图目录"), [&](Solution& solution,Workflow&,Node& draft) -> Check {
                    auto it = std::ranges::find_if(solution.resources,[&](const auto& resource) {
                        const auto* directory = std::get_if<OutputPathResource>(&resource.location);
                        return directory && directory->directory == selected_path;
                    });
                    if (it == solution.resources.end()) {
                        auto created = IdFactory::generate<ResourceId>();
                        if (auto* failure = std::get_if<Diagnostic>(&created)) { return *failure; }
                        OutputPathResource directory{selected_path,OutputNaming::SequenceNumber,"image","png",
                            OutputOverwrite::UniqueSuffix,std::numeric_limits<std::uint64_t>::max()};
                        ResourceDefinition resource{std::get<ResourceId>(created), utf8(path), ResourceKind::OutputPath, std::move(directory)};
                        auto checked = validate_resource_definition(resource);
                        if (auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
                        solution.resources.push_back(std::move(resource));
                        it = std::prev(solution.resources.end());
                    }
                    write_resource_binding(draft,slot,ResourceReference{it->id,ResourceKind::OutputPath,{}});
                    return std::monostate{};
                });
            });
        choose->setProperty("slot", id_text(slot.slot));
        choose->setAccessibleName(QObject::tr("选择%1").arg(row_label));
        row->addWidget(choose);
    }
    if (file_resource_kind(slot.kind) && (!locked_file || context.hash_file)) {
        row->addWidget(action(owner, QObject::tr("文件…"), "chooseExternalResource",
            [context, id = flow.id, selected = node.id, slot] { select_external_file(context, id, selected, slot); }));
    }
    if (source_camera) {
        const auto save_device = [context, id = flow.id, selected = node.id, slot](std::optional<ResourceId> original) {
            const auto& catalog = context.model.draft().resources;
            const auto found = original ? std::ranges::find(catalog, *original, &ResourceDefinition::id) : catalog.end();
            if (original && (found == catalog.end() || !is_camera_device(*found))) { return; }
            const auto* previous = original ? &*found : nullptr;
            auto edited = edit_camera_device(context.owner, previous, &context.model.draft());
            if (!edited) { return; }
            context.edit_node(id, selected, QStringLiteral("Configure camera device"),
                [&](Solution& solution, Workflow&, Node& draft) -> Check {
                const auto entry = std::ranges::find(solution.resources, edited->id, &ResourceDefinition::id);
                if (entry == solution.resources.end()) { solution.resources.push_back(*edited); }
                else { *entry = *edited; }
                write_resource_binding(draft, slot, ResourceReference{edited->id, ResourceKind::Device, {}});
                return std::monostate{};
            });
        };
        const auto& open = context.camera_manager;
        if (open) {
            auto* manager = new QToolButton(owner);
            manager->setObjectName(QStringLiteral("openSourceCameraManager"));
            manager->setIcon(workspace_icon(WorkspaceIcon::Camera, configuration_colors().secondary));
            manager->setStyleSheet(QStringLiteral(
                "QToolButton { background:transparent; border:1px solid transparent; padding:2px; }"
                "QToolButton:hover:enabled, QToolButton:focus { background:#fff8ef; border-color:#e99546; }"));
            manager->setToolTip(QObject::tr("相机管理"));
            manager->setAccessibleName(manager->toolTip());
            QObject::connect(manager, &QToolButton::clicked, owner, [context, open, id = flow.id, selected = node.id, slot] {
                guarded(context.owner, [&] { open(bound_device(context.model, id, selected, slot.slot)); });
            });
            row->addWidget(manager);
        } else {
            row->addWidget(action(owner, QStringLiteral("New…"), "newCameraDevice", [save_device] { save_device({}); }));
            if (bound != node.resources.end()) {
                row->addWidget(action(owner, QStringLiteral("Edit device…"), "editCameraDevice",
                    [save_device, resource = bound->resource.id] { save_device(resource); }));
            }
        }
    }
    form.addRow(!row_label.isEmpty() ? row_label : source_camera ? QObject::tr("关联相机") : id_text(slot.slot), row);
}

Choices<SharedTargetId> compatible_targets(const Solution& solution, const SharedTargetRequirement& requirement)
{
    Choices<SharedTargetId> choices;
    const auto add = [&](const auto& definition) {
        choices.emplace_back(QStringLiteral("%1 [%2]").arg(qtext(definition.name), qtext(definition.id.to_string())), definition.id);
    };
    if (requirement.kind == SharedTargetKind::Variable) {
        for (const auto& item : solution.variables) { if (item.type == requirement.type) { add(item); } }
    } else {
        for (const auto& item : solution.queues) { if (item.message_schema == requirement.type) { add(item); } }
    }
    return choices;
}

QString target_label(const Choices<SharedTargetId>& choices, const SharedTargetId& target)
{
    for (const auto& [label, id] : choices) { if (target == id) { return label; } }
    return QStringLiteral("Unavailable [%1]").arg(std::visit([](const auto& id) { return qtext(id.to_string()); }, target));
}

void shared_targets(QVBoxLayout& panel, const InspectorContext& context, const Workflow& flow, const Node& node,
    const SharedTargetRequirement& requirement)
{
    const auto choices = compatible_targets(context.model.draft(), requirement);
    const auto current = std::get<ToolConfiguration>(node.configuration).shared_targets;
    const auto title = requirement.kind == SharedTargetKind::Variable ? QStringLiteral("Global variables") : QStringLiteral("Queues");
    auto* group = section(panel, title);
    auto* form = new QFormLayout(group);
    QStringList labels;
    for (const auto& target : current) { labels.append(target_label(choices, target)); }
    const auto summary = labels.isEmpty() ? QStringLiteral("Select target…") : labels.join(QStringLiteral(" → "));
    auto* button = action(group, button_text(summary), "editSharedTargets", [=, id = flow.id, selected = node.id] {
        QDialog dialog(context.owner);
        dialog.setWindowTitle(title);
        auto* layout = new QVBoxLayout(&dialog);
        auto* picker = new QComboBox(&dialog);
        picker->setObjectName(QStringLiteral("compatibleSharedTargets"));
        for (const auto& [label, target] : choices) { picker->addItem(label); }
        if (!requirement.multiple && current.size() == 1) {
            picker->setCurrentIndex(picker->findText(target_label(choices, current.front())));
        }
        layout->addWidget(picker);
        auto* list = new QListWidget(&dialog);
        list->setObjectName(QStringLiteral("orderedSharedTargets"));
        layout->addWidget(list);
        auto targets = current;
        auto* edits = new QHBoxLayout;
        const auto render = [&](int row) {
            list->clear();
            for (const auto& target : targets) { list->addItem(target_label(choices, target)); }
            if (list->count()) { list->setCurrentRow(std::clamp(row, 0, list->count() - 1)); }
        };
        render(0);
        auto* set = action(&dialog, requirement.multiple ? QStringLiteral("Add") : QStringLiteral("Set"), "setSharedTarget", [&] {
            if (picker->currentIndex() < 0) { return; }
            const auto& target = choices[static_cast<std::size_t>(picker->currentIndex())].second;
            if (!requirement.multiple) { targets = {target}; }
            else if (std::ranges::find(targets, target) == targets.end()) { targets.push_back(target); }
            render(static_cast<int>(std::ranges::find(targets, target) - targets.begin()));
        });
        set->setEnabled(!choices.empty());
        edits->addWidget(set);
        edits->addWidget(action(&dialog, QStringLiteral("Remove"), "removeSharedTarget", [&] {
            const auto index = list->currentRow();
            if (index >= 0) { targets.erase(targets.begin() + index); render(index); }
        }));
        const auto move = [&](int delta) {
            const auto index = list->currentRow(), other = index + delta;
            if (index < 0 || other < 0 || other >= list->count()) { return; }
            std::iter_swap(targets.begin() + index, targets.begin() + other);
            render(other);
        };
        if (requirement.multiple) {
            edits->addWidget(action(&dialog, QStringLiteral("↑"), "earlierSharedTarget", [&] { move(-1); }));
            edits->addWidget(action(&dialog, QStringLiteral("↓"), "laterSharedTarget", [&] { move(1); }));
        }
        layout->addLayout(edits);
        close_buttons(dialog, *layout);
        if (dialog.exec() != QDialog::Accepted || targets == current) { return; }
        context.edit_node(id, selected, QStringLiteral("Change shared targets"), [&](Solution& solution, Workflow&, Node& editing) -> Check {
            if (!targets.empty()) {
                const auto* tool = metadata(context.registry, editing);
                if (!tool) { return error(ErrorCode::UnknownTool, "The selected tool metadata is unavailable."); }
                auto shape = validate_shared_targets(*tool, targets);
                if (const auto* failure = std::get_if<Diagnostic>(&shape)) { return *failure; }
            }
            const auto compatible = compatible_targets(solution, requirement);
            for (const auto& target : targets) {
                if (std::ranges::none_of(compatible, [&](const auto& item) { return item.second == target; })) {
                    return error(ErrorCode::TypeMismatch, "A selected shared target is missing or has an incompatible type.");
                }
            }
            std::get<ToolConfiguration>(editing.configuration).shared_targets = targets;
            return std::monostate{};
        });
    });
    button->setToolTip(summary);
    form->addRow(type_text(requirement.type), button);
}

Check next_interface_version(const Solution& solution, const ToolRegistry& registry, PublicInterface& interface);

const ResourceDefinition* source_camera_device(const Solution& solution, const Node& node)
{
    const auto slot = std::ranges::find(node.resources, source_key<SchemaId>("camera"), &NodeResourceBinding::slot);
    if (slot == node.resources.end()) { return nullptr; }
    const auto camera = std::ranges::find(solution.resources, slot->resource.id, &ResourceDefinition::id);
    return camera == solution.resources.end() ? nullptr : &*camera;
}

std::optional<InputId> source_workflow_image_input(const Workflow& flow, const Node& node)
{
    const auto image = std::ranges::find(node.bindings, BindingTarget{source_key<InputId>("image")}, &Binding::target);
    if (image == node.bindings.end() || image->sources.size() != 1) { return std::nullopt; }
    const auto* ref = std::get_if<ScopedInputReference>(&image->sources.front());
    if (!ref || ref->workflow != flow.id || ref->group || !ref->selector.empty()) { return std::nullopt; }
    return ref->input;
}

void edit_source_camera_trigger(const InspectorContext& context, WorkflowId flow_id, NodeId node_id,
    const std::optional<WorkflowTrigger>& current, std::optional<InputId> prior, const DataType& type)
{
    const auto image_id = source_key<InputId>("image");
    const auto& solution = context.model.draft();
    const auto* original = find_workflow(solution, flow_id);
    const auto* source = original ? find_node(*original, node_id) : nullptr;
    if (!source || original->trigger != current || (current && !current->camera)) { return; }
    Workflow offered{original->id, original->name, original->interface, {}, {}, {}, {}, {}};
    offered.trigger = current;
    Solution choices{solution.id, solution.name, solution.format_version, solution.revision, {}, solution.resources, {}, {}, solution.coordinates};
    auto candidate = *source;
    auto frame = ensure_source_frame(choices, candidate, false);
    if (const auto* bad = std::get_if<Diagnostic>(&frame)) { warn(context.owner, qtext(bad->message)); return; }
    const auto* origin = source_value(candidate, "frame_origin");
    if (!origin || !origin->as_point2d()) { warn(context.owner, QObject::tr("请先选择固定的像素坐标系。")); return; }
    const auto coordinates = origin->as_point2d()->coordinate_frame;
    auto& ports = offered.interface.inputs;
    const auto choose_port = [&](const char* spelling, const char* label, const DataType& kind, ValueSemantics semantics) {
        const auto found = std::ranges::find_if(ports, [&](const InputDescriptor& p) {
            return p.type == kind && (kind != DataType::image() || p.semantics.unit == MeasurementUnit::Unspecified
                || p.semantics.unit == MeasurementUnit::Pixel);
        });
        if (found != ports.end()) { return found->id; }
        auto id = source_key<InputId>(spelling);
        for (unsigned i = 1; std::ranges::find(ports, id, &InputDescriptor::id) != ports.end(); ++i) {
            id = source_key<InputId>(std::string(spelling) + "." + std::to_string(i));
        }
        ports.push_back({id, label, kind, true, {}, {}, {}, semantics});
        return id;
    };
    const auto default_frame = choose_port("frame", "相机帧号", DataType::integer(), {});
    const auto default_image = choose_port("image", "相机图像", DataType::image(), {MeasurementUnit::Pixel, coordinates});
    const auto* camera = source_camera_device(solution, *source);
    const auto source_id = current ? current->source : source_key<SchemaId>("camera." + node_id.to_string());
    if (!current && camera) {
        const auto mode = source_enum(*source, "mode", "Single");
        const auto* timeout = source_value(*source, "timeout_ms");
        const auto configured = infrastructure::camera_acquisition_settings(*camera);
        if (const auto* bad = std::get_if<Diagnostic>(&configured)) { warn(context.owner, qtext(bad->message)); return; }
        const auto settings = std::get<std::optional<infrastructure::CameraAcquisitionSettings>>(configured).value_or(
            infrastructure::CameraAcquisitionSettings{
                mode == "Continuous" ? CameraMode::Continuous : mode == "Software" ? CameraMode::Software :
                    mode == "Hardware" ? CameraMode::Hardware : CameraMode::Single,
                std::chrono::milliseconds{timeout && timeout->as_int64() ? *timeout->as_int64() : 1000}});
        offered.trigger = WorkflowTrigger{TriggerMode::External, source_id, default_frame, 0,
            CameraTriggerBinding{camera->id, prior.value_or(default_image), coordinates, settings.mode,
                static_cast<std::uint32_t>(settings.timeout.count()),
                std::get<std::optional<infrastructure::CameraAcquisitionSettings>>(configured).has_value()}};
    }
    QDialog dialog(context.owner);
    dialog.setWindowTitle(QObject::tr("相机帧启动流程"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* number = new QComboBox(&dialog);
    number->setObjectName(QStringLiteral("sourceTriggerFrameInput"));
    for (const auto& p : ports) {
        if (p.type == DataType::integer()) { number->addItem(qtext(p.display_name), id_text(p.id)); }
    }
    number->setCurrentIndex(number->findData(id_text(current ? current->frame_input : default_frame)));
    auto* header = new QFormLayout;
    header->addRow(QObject::tr("帧号输入"), number);
    layout->addLayout(header);
    auto* setup = new CameraTriggerEditor(&dialog, choices, offered, current.has_value());
    layout->addWidget(setup);
    // Existing workflow inputs can also feed other nodes. Keep their identities when editing from one node.
    if (current) {
        number->setEnabled(false);
        setup->retain_binding(*current->camera);
    } else if (prior) {
        setup->retain_image_input(*prior);
    }
    close_buttons(dialog, *layout);
    if (dialog.exec() != QDialog::Accepted) { return; }
    if (number->currentIndex() < 0) { warn(context.owner, QObject::tr("请先在流程属性中修复帧号输入。")); return; }
    const auto selected = setup->binding();
    if (const auto* failure = std::get_if<Diagnostic>(&selected)) { warn(context.owner, qtext(failure->message)); return; }
    const auto chosen = std::get<CameraTriggerBinding>(selected);
    const WorkflowTrigger next{TriggerMode::External, source_id, source_key<InputId>(utf8(number->currentData().toString())), 0, chosen};
    context.edit_node(flow_id, node_id, QObject::tr("配置相机帧触发与节点绑定"), [&](Solution& draft, Workflow& workflow, Node& target) -> Check {
        if (workflow.trigger != current) { return error(ErrorCode::InvalidState, "Workflow trigger changed during editing."); }
        if (const auto* added = setup->new_device()) { draft.resources.push_back(*added); }
        if (std::ranges::find(draft.coordinates, chosen.coordinate_frame, &CoordinateFrameDefinition::id) == draft.coordinates.end()) {
            const auto coordinate = std::ranges::find(choices.coordinates, chosen.coordinate_frame, &CoordinateFrameDefinition::id);
            if (coordinate == choices.coordinates.end()) { return error(ErrorCode::InvalidCoordinate, "Missing camera pixel coordinates."); }
            draft.coordinates.push_back(*coordinate);
        }
        const auto size = workflow.interface.inputs.size();
        for (const auto& port : ports) {
            if ((port.id == chosen.image_input || port.id == next.frame_input)
                && std::ranges::find(workflow.interface.inputs, port.id, &InputDescriptor::id) == workflow.interface.inputs.end()) {
                workflow.interface.inputs.push_back(port);
            }
        }
        if (size != workflow.interface.inputs.size()) {
            auto version = next_interface_version(draft, context.registry, workflow.interface);
            if (std::holds_alternative<Diagnostic>(version)) { return version; }
        }
        workflow.trigger = next;
        set_source_value(target, "camera_input", std::get<ConfigValue>(ConfigValue::enumeration(type, source_key<EnumMemberId>("Delivered"))));
        replace_binding(target, image_id, Binding{image_id, {ScopedInputReference{flow_id, {}, chosen.image_input, {}}}});
        auto checked = validate_workflow_trigger(workflow);
        if (std::holds_alternative<Diagnostic>(checked)) { return checked; }
        return validate_camera_trigger_ownership(draft, workflow, context.registry.descriptors());
    });
}

void source_camera_trigger(QFormLayout& form, const InspectorContext& context, const Workflow& flow,
    const Node& node, const ParameterDescriptor& input_mode)
{
    const auto current = flow.trigger;
    if (current) {
        QString summary = id_text(current->source);
        if (current->camera) {
            const auto& resources = context.model.draft().resources;
            const auto device = std::ranges::find(resources, current->camera->device, &ResourceDefinition::id);
            if (device != resources.end()) { summary = qtext(device->name) + QStringLiteral(" · ") + summary; }
            summary += QObject::tr(" · 帧号 %1 · 图像 %2").arg(id_text(current->frame_input), id_text(current->camera->image_input));
        }
        auto* label = new QLabel(summary, form.parentWidget());
        label->setWordWrap(true);
        label->setObjectName(QStringLiteral("sourceCameraTriggerSummary"));
        form.addRow(QObject::tr("当前流程触发源"), label);
    }
    const auto image_id = source_key<InputId>("image");
    const auto image = std::ranges::find(node.bindings, BindingTarget{image_id}, &Binding::target);
    const auto input = source_workflow_image_input(flow, node);
    const auto slot = source_key<SchemaId>("camera");
    const auto bound = std::ranges::find(node.resources, slot, &NodeResourceBinding::slot);
    const bool delivered = source_enum(node, "camera_input", "Acquire") == "Delivered";
    const bool linked = delivered && current && current->camera && input == current->camera->image_input;
    auto* button = action(form.parentWidget(), linked ? QObject::tr("查看 / 编辑相机帧触发…") : QObject::tr("相机帧启动流程…"),
        "configureSourceCameraTrigger", [context, flow_id = flow.id, node_id = node.id, current,
        input, type = input_mode.type] {
            edit_source_camera_trigger(context, flow_id, node_id, current, input, type);
        });
    QString unavailable;
    if (parent_of(flow, node.id)) { unavailable = QObject::tr("请在流程顶层节点绑定公共图像输入。"); }
    else if (current && !current->camera) { unavailable = QObject::tr("流程已有其他触发源，请先在流程属性中调整。"); }
    else if (image != node.bindings.end() && (!input || (current && current->camera->image_input != *input))) {
        unavailable = QObject::tr("节点已有其他图像绑定，请先在输入设置中调整。");
    } else if (!delivered && current && bound != node.resources.end() && current->camera->device != bound->resource.id) {
        unavailable = QObject::tr("流程触发器已关联另一台相机。");
    }
    form.addRow(button);
    if (!unavailable.isEmpty()) {
        button->setEnabled(false);
        auto* explanation = new QLabel(unavailable, form.parentWidget());
        explanation->setWordWrap(true);
        form.addRow(explanation);
        if (current) {
            form.addRow(action(form.parentWidget(), QObject::tr("打开流程触发设置…"), "openSourceWorkflowTrigger",
                [context, id = flow.id] { edit_trigger(context, id); }));
        }
    }
}

void image_source_settings(QVBoxLayout& panel, const InspectorContext& context, const Workflow& flow,
    const Node& node, const ToolDescriptor& tool)
{
    const auto group = [](QVBoxLayout& page, const char* title) {
        auto* fields = new QFormLayout(section(page, QObject::tr(title)));
        fields->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        fields->setRowWrapPolicy(QFormLayout::WrapLongRows);
        return fields;
    };
    auto* form = group(panel, "基本参数");
    const auto parameter = [&](std::string_view name) -> const ParameterDescriptor* {
        const auto it = std::ranges::find_if(tool.parameters, [&](const auto& p) { return p.id.text() == name; });
        return it == tool.parameters.end() ? nullptr : &*it;
    };
    const auto bind = [&](const char* name, const char* label) {
        if (const auto* p = parameter(name)) {
            auto target = *p;
            target.display_name = utf8(QObject::tr(label));
            binding_row(*form, form->parentWidget(), context, flow, node, target);
        }
    };
    const auto fixed = [&](const char* name, const char* label, const ParameterDescriptor* subscription = nullptr) {
        const auto* p = parameter(name);
        if (!p) { return; }
        const auto* value = source_value(node, name);
        if (!value && p->default_value) { value = &*p->default_value; }
        auto* owner = form->parentWidget();
        const auto commit = [context, id = flow.id, selected = node.id, name, descriptor = *p](const ConfigValue& next) {
            const auto checked = check_constants(descriptor, Binding{descriptor.id,{next}});
            if (const auto* failure = std::get_if<Diagnostic>(&checked)) { warn(context.owner,qtext(failure->message)); return false; }
            return context.edit_node(id, selected, QObject::tr("编辑图像源参数"), [&](Solution& solution, Workflow&, Node& target) -> Check {
                set_source_value(target, name, next);
                if (std::string_view(name) == "stitch" && next.as_bool() && *next.as_bool()) {
                    return ensure_source_frame(solution, target, true);
                }
                return std::monostate{};
            });
        };
        QWidget* field = nullptr;
        if (p->type.kind() == TypeKind::Bool) {
            field = checkbox(owner, value && value->as_bool() && *value->as_bool(), name,
                [commit](bool enabled) { return commit(ConfigValue::boolean(enabled)); });
        } else if (p->type.kind() == TypeKind::Enum) {
            auto* combo = new QComboBox(owner);
            const static QHash<QString, QString> labels{{"Local","本地图像"},{"Camera","相机"},{"SDK","SDK"},
                {"Gray8","Mono8"},{"Native8","保留原格式（兼容）"},{"RGB24","RGB24"},{"Acquire","执行时取帧"},
                {"Delivered","使用本轮输入帧"},{"Single","单次采集"},{"Continuous","连续采集"},{"Software","软触发"},{"Hardware","硬触发"}};
            for (const auto& member : p->type.enum_members()) {
                const auto key = id_text(member.id);
                combo->addItem(labels.value(key, key), key);
            }
            if (value && value->as_enum()) { combo->setCurrentIndex(combo->findData(id_text(*value->as_enum()))); }
            QObject::connect(combo, &QComboBox::activated, owner, [combo, type = p->type, commit](int index) {
                const auto& member = type.enum_members()[static_cast<std::size_t>(index)];
                const auto next = ConfigValue::enumeration(type, member.id);
                if (const auto* v = std::get_if<ConfigValue>(&next)) { commit(*v); }
            });
            field = combo;
        } else {
            field = scalar_editor(owner, p->type, value, p->constraints, [commit](const ConfigValue& v) {
                return commit(v) ? QString{} : QObject::tr("修改未生效");
            });
        }
        if (!field) { return; }
        field->setObjectName(QStringLiteral("source_") + QString::fromLatin1(name));
        field->setAccessibleName(QObject::tr(label));
        if (!subscription) { form->addRow(QObject::tr(label), field); return; }
        auto target = *subscription;
        target.display_name = "订阅 SN";
        const auto binding = std::ranges::find(node.bindings, BindingTarget{target.id}, &Binding::target);
        const bool bound = binding != node.bindings.end() && !binding->sources.empty();
        auto* button = action(owner, bound ? QObject::tr("已订阅…") : QObject::tr("订阅…"), "editBinding",
            [context, id = flow.id, selected = node.id, target] { open_binding(context, id, selected, target); });
        button->setProperty("bindingTarget", id_text(target.id));
        button->setProperty("bindingIsParameter", true);
        button->setAccessibleName(QObject::tr("订阅 SN"));
        button->setToolTip(bound ? source_text(context.model.draft(), binding->sources.front()) : QObject::tr("选择本轮 SN 的订阅来源"));
        auto* row = new QHBoxLayout;
        row->addWidget(field, 1);
        row->addWidget(button);
        form->addRow(QObject::tr(label), row);
    };
    fixed("source_type", "图像源");
    const auto source = source_enum(node, "source_type", "Local");
    const bool local = source == "Local", camera = source == "Camera";
    const bool active = camera && source_enum(node, "camera_input", "Acquire") == "Acquire";
    if (local) {
        fixed("decode_mode", "像素格式");
        fixed("embed_images", "方案存图");
        fixed("show_name", "显示图像名称");
    } else if (camera) {
        if (active) {
            for (const auto& slot : tool.resources) {
                if (slot.slot.text() == "camera") { resource_row(*form, form->parentWidget(), context, flow, node, slot); }
            }
            fixed("control_exposure", "控制曝光");
            if (source_flag(node, "control_exposure")) { bind("exposure_us", "曝光（µs）"); }
            fixed("control_gain", "控制增益");
            if (source_flag(node, "control_gain")) { bind("gain", "增益"); }
        } else {
            auto* origin = new QLabel(QObject::tr("由本轮图像输入提供"), form->parentWidget());
            origin->setObjectName(QStringLiteral("sourceDeliveredCamera"));
            origin->setTextFormat(Qt::PlainText);
            origin->setWordWrap(true);
            if (flow.trigger && flow.trigger->camera && source_workflow_image_input(flow, node) == flow.trigger->camera->image_input) {
                const auto& resources = context.model.draft().resources;
                const auto id = flow.trigger->camera->device;
                const auto device = std::ranges::find(resources, id, &ResourceDefinition::id);
                const auto name = device != resources.end() && is_camera_device(*device)
                    ? qtext(device->name) : QObject::tr("相机不可用 [%1]").arg(short_id(id));
                origin->setText(QObject::tr("%1（流程触发相机）").arg(name));
                origin->setToolTip(QObject::tr("在流程的触发设置中更换相机。"));
            }
            form->addRow(QObject::tr("关联相机"), origin);
        }
    }
    fixed("sn_initial", "SN 初始值", local ? parameter("sn_subscription") : nullptr);
    if (local) { fixed("cache_size", "图片缓存（张）"); }
    if (!local || source_enum(node, "decode_mode", "Gray8") != "Gray8") { fixed("output_mono8", "输出 Mono8"); }
    fixed("stitch", "拼接使能");
    if (source_flag(node, "stitch")) {
        if (local) { bind("stitch_origin", "拼接坐标系"); }
        fixed("stitch_start", "起始高度（px）"); fixed("stitch_height", "拼接高度（px）");
        fixed("clear_on_trigger", "触发清空");
        if (source_flag(node, "clear_on_trigger")) { bind("clear_value", "触发变量"); }
    }
    if (local) { bind("frame_origin", "图像坐标系"); }
    form = group(panel, "触发设置");
    if (local) { fixed("auto_next", "自动切换"); fixed("stop_at_end", "最后一张停止"); }
    fixed("filter_enabled", "字符触发过滤");
    if (source_flag(node, "filter_enabled")) { bind("message", "输入字符"); fixed("trigger_text", "触发字符"); }
    if (local) {
        form = group(panel, "订阅图片文件夹");
        fixed("subscribe_folder", "订阅文件夹");
        if (source_flag(node, "subscribe_folder")) {
            bind("folder_path", "图像路径（绝对／UNC）"); fixed("refresh_thumbnails", "更新缩略图"); fixed("trigger_flow", "触发流程执行");
        }
    }
    if (local) { return; }
    form = group(panel, camera ? "相机取帧" : "流程图像输入");
    if (camera) {
        fixed("camera_input", "取帧方式");
        if (const auto* resource = source_camera_device(context.model.draft(), node); active && resource) {
            const auto configured = infrastructure::camera_acquisition_settings(*resource);
            const auto* settings = std::get_if<std::optional<infrastructure::CameraAcquisitionSettings>>(&configured);
            if (settings && !settings->has_value()) {
                fixed("mode", "采集模式");
                fixed("timeout_ms", "超时（ms）");
            } else if (settings) {
                const auto mode = (*settings)->mode;
                const auto text = mode == CameraMode::Single ? QObject::tr("单次采集") : mode == CameraMode::Continuous ?
                    QObject::tr("连续采集") : mode == CameraMode::Software ? QObject::tr("软触发") : QObject::tr("硬触发");
                auto* value = new QLabel(QObject::tr("%1，取帧超时 %2 ms").arg(text).arg((*settings)->timeout.count()), form->parentWidget());
                value->setObjectName(QStringLiteral("sourceSharedAcquisition"));
                form->addRow(QObject::tr("方案相机设置"), value);
            }
        }
    }
    if (!active) {
        for (const auto& input : tool.inputs) {
            if (input.id.text() != "image") { continue; }
            binding_row(*form, form->parentWidget(), context, flow, node, input);
            const bool unbound = std::ranges::find(node.bindings,BindingTarget{input.id},&Binding::target) == node.bindings.end();
            if (unbound && std::ranges::find(flow.containment,node.id,&Containment::child) == flow.containment.end()
                && std::ranges::none_of(flow.interface.inputs, [](const auto& p) { return p.type == DataType::image(); })) {
                form->addRow(action(form->parentWidget(),QObject::tr("创建并绑定流程图像输入"),"createSourceFlowInput",
                    [context,id=flow.id,selected=node.id,input] {
                        context.edit_node(id,selected,QObject::tr("创建并绑定流程图像输入"),[&](Solution& draft,Workflow& workflow,Node& target) -> Check {
                            auto port = input;
                            if (std::ranges::find(workflow.interface.inputs,port.id,&InputDescriptor::id) != workflow.interface.inputs.end()) {
                                port.id = source_key<InputId>("frame." + selected.to_string());
                            }
                            if (auto version = next_interface_version(draft,context.registry,workflow.interface);
                                std::holds_alternative<Diagnostic>(version)) { return version; }
                            workflow.interface.inputs.push_back(port);
                            replace_binding(target,input.id,Binding{input.id,{ScopedInputReference{id,{},port.id,{}}}});
                            return std::monostate{};
                        });
                    }));
            }
        }
    }
    if (active || source_flag(node, "stitch")) {
        form = group(panel, "坐标系");
        if (active) { bind("frame_origin", "图像坐标系"); }
        if (source_flag(node, "stitch")) { bind("stitch_origin", "拼接坐标系"); }
    }
    if (camera) {
        form = group(panel, "流程触发");
        source_camera_trigger(*form, context, flow, node, *parameter("camera_input"));
    }
}

Choices<TypedSource> subscription_sources(const InspectorContext& context, const Workflow& flow, NodeId node,
    const BindingSource* prior, std::span<const BindingSourceKind> kinds, const AvailabilityPolicy& availability = {})
{
    Choices<TypedSource> options;
    for (const auto kind : kinds) {
        for (auto& option : binding_choices(context.model.draft(), flow, node, context.registry, kind, prior, availability)) {
            options.push_back(std::move(option));
        }
    }
    return options;
}

void choose_condition_source(const InspectorContext& context, WorkflowId flow_id, NodeId node_id, InputId input)
{
    const auto& solution = context.model.draft();
    const auto* flow = find_workflow(solution, flow_id);
    const auto* node = flow ? find_node(*flow, node_id) : nullptr;
    const auto* descriptor = node ? metadata(context.registry, *node) : nullptr;
    if (!descriptor) { return; }
    const auto projected = specialize_tool(*descriptor, *node);
    const auto target = std::ranges::find(projected.inputs, input, &InputDescriptor::id);
    if (target == projected.inputs.end()) { return; }
    const auto binding = std::ranges::find(node->bindings, BindingTarget{input}, &Binding::target);
    const auto* current = binding != node->bindings.end() && binding->sources.size() == 1 ? &binding->sources.front() : nullptr;
    const auto availability = binding == node->bindings.end() ? AvailabilityPolicy{} : binding->availability;
    const auto choices = [&](const BindingSource* prior) {
        return subscription_sources(context, *flow, node_id, prior, target->binding.allowed_sources, availability);
    };
    const auto conversion = [](const DataType& type) {
        return type.kind() == TypeKind::Optional ? ConversionKind::Exact : ConversionKind::WrapOptional;
    };
    const PickIndex pick_index = target->binding.allow_dynamic_index ? index_picker(choices) : PickIndex{};
    const auto selected = choose_reference(context.owner, choices(current), current,
        [&](BindingSourceKind kind, const DataType& type, const ValueSemantics&) -> Check {
            return validate_binding(*target, kind, type, conversion(type));
        }, pick_index, &solution);
    if (!selected || (current && selected->source == *current && binding->conversion == conversion(selected->type))) { return; }
    context.edit_node(flow_id, node_id, QObject::tr("订阅条件来源"), [&](Solution& candidate, Workflow& workflow, Node& draft) -> Check {
        replace_binding(draft, input, Binding{input, {selected->source}, BindingCardinality::SingleSource, conversion(selected->type), availability});
        return validate_edited_binding(candidate, workflow, draft, input, context.registry.descriptors());
    });
}

SendDataEditor* send_settings(QVBoxLayout& layout, const InspectorContext& context, const Workflow& flow,
    const Node& node, QString selection, const std::function<void()>& manage)
{
    namespace send = tools::send_data;
    const auto& scheme = context.model.draft();
    const auto ref = std::get<ToolConfiguration>(node.configuration).send_definition;
    {
        auto* choices = new QComboBox(layout.parentWidget());
        choices->setAccessibleName(QObject::tr("方案发送事件"));
        choices->addItem(QObject::tr("未选择发送事件"));
        for (const auto& d : scheme.send_definitions) choices->addItem(QString::fromStdString(d.name),QString::fromStdString(d.id.to_string()));
        if (ref) choices->setCurrentIndex(choices->findData(QString::fromStdString(ref->to_string())));
        layout.addWidget(choices);
        QObject::connect(choices,&QComboBox::activated,choices,[context,id=flow.id,nid=node.id,choices,ref](int index) {
            std::optional<SendDefinitionId> selected;
            if(index>0) selected=std::get<SendDefinitionId>(IdFactory::parse<SendDefinitionId>(choices->itemData(index).toString().toStdString()));
            if (selected == ref) return;
            const auto& s=context.model.draft();
            const auto* f=find_workflow(s,id);
            const auto* current=f?find_node(*f,nid):nullptr;
            if(!current)return;
            const auto* descriptor=metadata(context.registry,*current);
            Node previous=*current, proposed=*current;
            (void)project_named_send(previous,s);
            auto& t=std::get<ToolConfiguration>(proposed.configuration);
            t.send_definition=selected; t.shared_targets.clear(); proposed.resources.clear(); proposed.bindings.clear();
            (void)project_named_send(proposed,s);
            const auto before=specialize_tool(*descriptor,previous);
            const auto after=specialize_tool(*descriptor,proposed);
            std::vector<Binding> retained;
            QStringList lost;
            for(const auto& b:current->bindings) {
                auto* key=std::get_if<InputId>(&b.target);
                if(!key)continue;
                auto old=std::ranges::find(before.inputs,*key,&InputDescriptor::id);
                auto next=std::ranges::find(after.inputs,*key,&InputDescriptor::id);
                if(old!=before.inputs.end() && next!=after.inputs.end() && old->type==next->type)retained.push_back(b);
                else lost<<id_text(*key);
            }
            const bool replace_direct=!ref && (!current->resources.empty() || !std::get<ToolConfiguration>(current->configuration).shared_targets.empty() ||
                std::ranges::any_of(current->bindings,[](const Binding& b){return std::holds_alternative<ParameterId>(b.target);}));
            if(replace_direct || !lost.isEmpty()) {
                QStringList changes;
                if(replace_direct)changes<<QObject::tr("原节点的目标和发送格式将由方案定义替换。");
                if(!lost.isEmpty())changes<<QObject::tr("以下输入与新格式不相容，需要重新绑定：%1。").arg(lost.join(QStringLiteral("、")));
                if(QMessageBox::question(context.owner,QObject::tr("切换发送配置"),changes.join(u'\n'))!=QMessageBox::Yes) {
                    choices->setCurrentIndex(ref?choices->findData(QString::fromStdString(ref->to_string())):0); return;
                }
            }
            context.edit_node(id,nid,QObject::tr("选择发送定义"),[&](Solution&,Workflow&,Node& n)->Check {
                std::get<ToolConfiguration>(n.configuration)=t;
                n.resources.clear(); n.bindings=std::move(retained);
                return std::monostate{};
            });
        });
    }
    if (ref) {
        Node projected=node;
        auto check=project_named_send(projected,scheme);
        if(auto* e=std::get_if<Diagnostic>(&check)) { layout.addWidget(new QLabel(qtext(e->message))); return nullptr; }
        const auto* desc=metadata(context.registry,projected);
        const auto tool=specialize_tool(*desc,projected);
        const auto d=std::ranges::find(scheme.send_definitions,*ref,&SendDefinition::id);
        const auto target=std::ranges::find(scheme.resources,d->device,&ResourceDefinition::id);
        auto* summary=new QLabel(QObject::tr("发送事件  %1\n绑定设备  %2\n发送格式  %3").arg(qtext(d->name),
            target==scheme.resources.end()?QObject::tr("缺失"):qtext(target->name),qtext(d->pattern)));
        summary->setTextFormat(Qt::PlainText); summary->setWordWrap(true);layout.addWidget(summary);
        auto* open=new QPushButton(QObject::tr("打开关联设备…"),layout.parentWidget());
        layout.addWidget(open);
        QObject::connect(open,&QPushButton::clicked,open,[context,device=d->device] { if(context.communication_manager)context.communication_manager(device); });
        auto* fields=new QFormLayout; layout.addLayout(fields);
        for(const auto& input:tool.inputs)binding_row(*fields,layout.parentWidget(),context,flow,node,input);
        std::vector<FixedToolParameter> parameters;
        for (const auto& binding : projected.bindings) {
            const auto* parameter = std::get_if<ParameterId>(&binding.target);
            if (!parameter || binding.sources.size() != 1) { continue; }
            if (const auto* value = std::get_if<ConfigValue>(&binding.sources.front())) {
                parameters.push_back({*parameter, *value});
            }
        }
        auto settings = send::configuration(parameters);
        if (const auto* error = std::get_if<Diagnostic>(&settings)) {
            layout.addWidget(new QLabel(qtext(error->message), layout.parentWidget()));
            return nullptr;
        }
        auto* preview = new SendDataEditor(std::get<send::Configuration>(std::move(settings)),
            target == scheme.resources.end() ? QObject::tr("目标设备缺失") : qtext(target->name),
            send_constant_inputs(projected, tool), layout.parentWidget());
        layout.addWidget(preview);
        return preview;
    }
    auto config = send::default_configuration();
    if (const auto* stored = source_value(node, send::settings_id)) {
        auto parsed = send::decode(*stored);
        if (const auto* issue = std::get_if<Diagnostic>(&parsed)) { layout.addWidget(new QLabel(qtext(issue->message))); return nullptr; }
        config = std::get<send::Configuration>(std::move(parsed));
    }
    const auto& solution = context.model.draft();
    SendDraft state{config, std::get<ToolConfiguration>(node.configuration).shared_targets};
    auto address = infrastructure::plc_node_address(node);
    if (const auto* issue = std::get_if<Diagnostic>(&address)) { layout.addWidget(new QLabel(qtext(issue->message))); return nullptr; }
    const auto slot = source_key<SchemaId>("endpoint");
    std::map<InputId, QString> sources;
    for (const auto& binding : node.bindings) {
        const auto* input = std::get_if<InputId>(&binding.target);
        if (!input || binding.sources.size() != 1) { continue; }
        const auto* output = std::get_if<OutputReference>(&binding.sources.front());
        sources.emplace(*input, output ? output_field_label({solution, context.registry, &flow, &node}, *output)
                                      : source_text(solution, binding.sources.front()));
    }
    const auto save = [context, flow_id = flow.id, node_id = node.id, config, slot](const SendDraft& next) {
        if (context.refresh_pending) { return; }
        context.edit_node(flow_id, node_id, QObject::tr("编辑发送数据"), [&](Solution&, Workflow&, Node& draft) -> Check {
            auto encoded = send::encode(next.settings);
            if (const auto* issue = std::get_if<Diagnostic>(&encoded)) { return *issue; }
            set_source_value(draft, send::settings_id, std::get<ConfigValue>(std::move(encoded)));
            std::get<ToolConfiguration>(draft.configuration).shared_targets = next.targets;
            if (config.destination != next.settings.destination) {
                std::erase_if(draft.resources, [&](const auto& item) { return item.slot == slot; });
                replace_binding(draft, source_key<ParameterId>("plc_address_id"), {});
            }
            for (const auto& old : config.rows) {
                const auto found = std::ranges::find(next.settings.rows, old.id, &send::Row::id);
                if (found == next.settings.rows.end() || found->type != old.type || found->optional != old.optional
                    || config.destination != next.settings.destination) { replace_binding(draft, old.id, {}); }
            }
            if (!next.settings.explicit_correlation) { replace_binding(draft, source_key<InputId>("correlation"), {}); }
            for (auto& binding : draft.bindings) {
                const auto* id = std::get_if<InputId>(&binding.target);
                if (id && std::ranges::find(next.settings.rows, *id, &send::Row::id) != next.settings.rows.end()) {
                    binding.availability.accepted_absence = send::accepted_absence(next.settings.ignore_invalid);
                }
            }
            return std::monostate{};
        });
    };
    const auto source = [context, flow_id = flow.id, node_id = node.id, config](InputId input, bool constant) {
        if (context.refresh_pending) { return; }
        const auto& solution = context.model.draft();
        const auto* flow = find_workflow(solution, flow_id);
        const auto* node = flow ? find_node(*flow, node_id) : nullptr;
        if (!node) { return; }
        auto next = config;
        const auto row = std::ranges::find(next.rows, input, &send::Row::id);
        const bool key = row == next.rows.end();
        const auto type = key ? DataType::string() : row->type;
        const auto binding = std::ranges::find(node->bindings, BindingTarget{input}, &Binding::target);
        const auto* prior = binding != node->bindings.end() && binding->sources.size() == 1 ? &binding->sources.front() : nullptr;
        const AvailabilityPolicy policy{key ? std::vector<MissingReason>{} : send::accepted_absence(next.ignore_invalid)};
        std::optional<TypedSource> selected;
        if (constant) {
            const auto value = edit_constant(context.owner, {solution, context.registry, flow, node}, type,
                prior ? std::get_if<ConfigValue>(prior) : nullptr, QObject::tr("发送常量"));
            if (value) { selected = TypedSource{*value, type, {}}; }
        } else {
            const auto choices = [&](const BindingSource* previous) {
                constexpr std::array kinds{BindingSourceKind::PublicInput, BindingSourceKind::RunOutput, BindingSourceKind::GlobalRead};
                auto available = subscription_sources(context, *flow, node_id, previous, kinds, policy);
                for (auto& [label, entry] : available) {
                    if (const auto* output = std::get_if<OutputReference>(&entry.source)) {
                        label = output_field_label({solution, context.registry, flow, node}, *output);
                    } else if (const auto* variable = std::get_if<GlobalReference>(&entry.source)) {
                        label = variable_label(solution, variable->variable);
                    } else { label = source_text(solution, entry.source); }
                }
                return available;
            };
            selected = choose_reference(context.owner, choices(prior), prior,
                [&](BindingSourceKind, const DataType& candidate, const ValueSemantics&) -> Check {
                    if (candidate == type || (!key && candidate == DataType::optional(type))) { return std::monostate{}; }
                    return error(ErrorCode::TypeMismatch, "请选择与发送项输入类型相符的来源。");
                }, index_picker(choices), &solution);
        }
        if (!selected) { return; }
        if (!key) { row->optional = selected->type.kind() == TypeKind::Optional; }
        context.edit_node(flow_id, node_id, QObject::tr("设置发送来源"), [&](Solution& candidate, Workflow& workflow, Node& draft) -> Check {
            auto encoded = send::encode(next);
            if (const auto* issue = std::get_if<Diagnostic>(&encoded)) { return *issue; }
            set_source_value(draft, send::settings_id, std::get<ConfigValue>(std::move(encoded)));
            replace_binding(draft, input, Binding{input, {selected->source}, BindingCardinality::SingleSource,
                key ? ConversionKind::Exact : ConversionKind::WrapOptional, policy});
            return validate_edited_binding(candidate, workflow, draft, input, context.registry.descriptors());
        });
    };
    const auto tool = specialize_tool(*metadata(context.registry, node), node);
    std::function<void()> open = manage;
    if (config.destination == send::Destination::Device && context.communication_manager) {
        open = [context, id = flow.id, selected = node.id, slot] {
            context.communication_manager(bound_device(context.model, id, selected, slot));
        };
    }
    auto* editor = new SendDataEditor(std::move(state), solution, std::move(sources), send_constant_inputs(node, tool),
        std::move(selection), save, source, std::move(open), layout.parentWidget());
    layout.addWidget(editor);
    return editor;
}

FormattingEditor* formatting_settings(QVBoxLayout& layout, const InspectorContext& context,
    const Workflow& flow, const Node& node, FormatSelection selection)
{
    using namespace tools::formatting;
    Configuration config;
    config.format_combine = source_flag(node, "format_combine");
    config.zero_fill = source_flag(node, "zero_fill", true);
    if (const auto* separator = source_value(node, "group_separator"); separator && separator->as_string()) {
        config.group_separator = *separator->as_string();
    }
    if (const auto* stored = source_value(node, "terminator")) {
        const auto parsed = decode_terminator(*stored);
        if (const auto* issue = std::get_if<Diagnostic>(&parsed)) {
            layout.addWidget(new QLabel(qtext(issue->message), layout.parentWidget()));
            return nullptr;
        }
        config.terminator = std::get<Terminator>(parsed);
    }
    if (const auto* stored = source_value(node, "groups")) {
        auto parsed = decode_groups(*stored);
        if (const auto* issue = std::get_if<Diagnostic>(&parsed)) {
            layout.addWidget(new QLabel(qtext(issue->message), layout.parentWidget()));
            return nullptr;
        }
        config.groups = std::get<std::vector<Group>>(std::move(parsed));
    }
    std::map<InputId, QString> sources;
    for (const auto& binding : node.bindings) {
        const auto* input = std::get_if<InputId>(&binding.target);
        if (!input || binding.sources.size() != 1) { continue; }
        const auto& ref = binding.sources.front();
        const auto* output = std::get_if<OutputReference>(&ref);
        sources.emplace(*input, output ? output_field_label({context.model.draft(), context.registry, &flow, &node}, *output)
                                      : source_text(context.model.draft(), ref));
    }
    const auto save = [context, flow_id = flow.id, node_id = node.id, original = config](const Configuration& next) {
        if (context.refresh_pending) { return; }
        auto groups = encode_groups(next.groups);
        if (const auto* issue = std::get_if<Diagnostic>(&groups)) { warn(context.owner, qtext(issue->message)); return; }
        const auto& encoded = std::get<ConfigValue>(groups);
        const bool changed_groups = std::get<ConfigValue>(encode_groups(original.groups)) != encoded;
        if (!changed_groups && next.format_combine == original.format_combine && next.zero_fill == original.zero_fill
            && next.terminator == original.terminator && next.group_separator == original.group_separator) { return; }
        context.edit_node(flow_id, node_id, QObject::tr("编辑格式化规则"), [&](Solution&, Workflow&, Node& draft) -> Check {
            if (changed_groups) {
                set_source_value(draft, "groups", encoded);
                std::map<InputId, DataType> inputs;
                for (const auto& group : next.groups) {
                    for (const auto& rule : group.rules) {
                        if (!rule.constant) { inputs.emplace(rule.id, source_type(rule)); }
                    }
                }
                for (const auto& group : original.groups) {
                    for (const auto& rule : group.rules) {
                        if (rule.constant) { continue; }
                        const auto found = inputs.find(rule.id);
                        if (found == inputs.end() || found->second != source_type(rule)) { replace_binding(draft, rule.id, {}); }
                    }
                }
            }
            if (next.format_combine != original.format_combine) { set_source_value(draft, "format_combine", ConfigValue::boolean(next.format_combine)); }
            if (next.zero_fill != original.zero_fill) { set_source_value(draft, "zero_fill", ConfigValue::boolean(next.zero_fill)); }
            if (next.terminator != original.terminator) { set_source_value(draft, "terminator", terminator_value(next.terminator)); }
            if (next.group_separator != original.group_separator) {
                auto text = ConfigValue::string(next.group_separator);
                if (const auto* issue = std::get_if<Diagnostic>(&text)) { return *issue; }
                set_source_value(draft, "group_separator", std::get<ConfigValue>(std::move(text)));
            }
            return std::monostate{};
        });
    };
    const auto subscribe = [context, flow_id = flow.id, node_id = node.id, config](InputId input) {
        const auto& solution = context.model.draft();
        const auto* current_flow = find_workflow(solution, flow_id);
        const auto* node = current_flow ? find_node(*current_flow, node_id) : nullptr;
        if (!node || context.refresh_pending) { return; }
        auto groups = config.groups;
        Rule* selected_rule = nullptr;
        for (auto& group : groups) {
            const auto found = std::ranges::find(group.rules, input, &Rule::id);
            if (found != group.rules.end()) { selected_rule = &*found; break; }
        }
        if (!selected_rule || selected_rule->constant) { return; }
        const auto binding = std::ranges::find(node->bindings, BindingTarget{input}, &Binding::target);
        const auto* prior = binding == node->bindings.end() || binding->sources.size() != 1 ? nullptr : &binding->sources.front();
        const auto choices = [&](const BindingSource* previous) {
            constexpr std::array kinds{BindingSourceKind::PublicInput, BindingSourceKind::RunOutput, BindingSourceKind::GlobalRead};
            return subscription_sources(context, *current_flow, node_id, previous, kinds);
        };
        const bool was_optional = selected_rule->optional;
        selected_rule->optional = false;
        const auto type = source_type(*selected_rule);
        const auto selected = choose_reference(context.owner, choices(prior), prior,
            [&](BindingSourceKind, const DataType& source, const ValueSemantics&) -> Check {
                if (source == type || source == DataType::optional(type)) { return std::monostate{}; }
                return error(ErrorCode::TypeMismatch, "请选择与格式项类型一致的来源或字段。");
            }, index_picker(choices), &solution);
        if (!selected) { return; }
        selected_rule->optional = selected->type.kind() == TypeKind::Optional;
        const AvailabilityPolicy policy{{MissingReason::NotSelected}};
        if (prior && *prior == selected->source && binding->conversion == ConversionKind::WrapOptional
            && binding->availability.accepted_absence == policy.accepted_absence
            && selected_rule->optional == was_optional) { return; }
        context.edit_node(flow_id, node_id, QObject::tr("订阅格式项"), [&](Solution& candidate, Workflow& workflow, Node& draft) -> Check {
            auto encoded = encode_groups(groups);
            if (const auto* issue = std::get_if<Diagnostic>(&encoded)) { return *issue; }
            set_source_value(draft, "groups", std::get<ConfigValue>(std::move(encoded)));
            replace_binding(draft, input, Binding{input, {selected->source}, BindingCardinality::SingleSource, ConversionKind::WrapOptional, policy});
            return validate_edited_binding(candidate, workflow, draft, input, context.registry.descriptors());
        });
    };
    auto* editor = new FormattingEditor(std::move(config), std::move(sources), std::move(selection), save, subscribe, layout.parentWidget());
    layout.addWidget(editor);
    return editor;
}

void branch_settings(QVBoxLayout& basic, const InspectorContext& context, const Workflow& flow,
    const Node& node, const ToolDescriptor& descriptor, const QString& selected)
{
    using namespace tools::integer_branch;
    auto* group = section(basic, QObject::tr("输入"));
    auto* form = new QFormLayout(group);
    binding_row(*form, group, context, flow, node, descriptor.inputs.front());
    auto mode = Mode::Value;
    if (const auto* configured = source_value(node, "mode")) {
        const auto parsed = decode_mode(*configured);
        if (const auto* issue = std::get_if<Diagnostic>(&parsed)) {
            basic.addWidget(new QLabel(qtext(issue->message), basic.parentWidget()));
            return;
        }
        mode = std::get<Mode>(parsed);
    }
    std::vector<BranchRoute> routes;
    if (const auto* configured = source_value(node, "routes")) {
        auto parsed = decode_routes(*configured);
        if (const auto* issue = std::get_if<Diagnostic>(&parsed)) {
            basic.addWidget(new QLabel(qtext(issue->message), basic.parentWidget()));
            return;
        }
        routes = std::get<std::vector<BranchRoute>>(std::move(parsed));
    }
    for (const auto& link : flow.control_links) {
        if (link.source != node.id || (link.output && (link.output == node.execution_policy.error_output
            || std::ranges::find(routes, *link.output, &BranchRoute::id) != routes.end()))) { continue; }
        const auto* target = find_node(flow, link.target);
        const auto port = link.output ? QObject::tr("已缺失的出口 %1").arg(id_text(*link.output)) : QObject::tr("不支持的普通完成出口");
        auto* remove = action(group, QObject::tr("移除连线"), "branchRemoveInvalidLink",
            [context, id = flow.id, selected = node.id, key = link.id] {
                context.edit_node(id, selected, QObject::tr("移除无效分支连线"), [&](Solution&, Workflow& draft, Node&) -> Check {
                    std::erase_if(draft.control_links, [&](const ControlLink& item) { return item.id == key; });
                    return std::monostate{};
                });
            });
        remove->setProperty("controlLinkId", QString::fromStdString(link.id.to_string()));
        form->addRow(QObject::tr("%1 → %2").arg(port, target ? qtext(target->name) : short_id(link.target)), remove);
    }
    const auto set_mode = [context, id = flow.id, branch = node.id](Mode next) {
        if (context.refresh_pending) { return; }
        context.edit_node(id, branch, QObject::tr("修改分支参数"), [&](Solution&, Workflow&, Node& draft) -> Check {
            set_source_value(draft, "mode", mode_value(next));
            return std::monostate{};
        });
    };
    branch_route_editor(basic, flow, node, mode, set_mode, routes, [context, id = flow.id, branch = node.id](
        const std::vector<BranchRoute>& next, ControlOutputId port, const RouteTargets& targets) {
        if (context.refresh_pending) { return; }
        context.edit_node(id, branch, QObject::tr("编辑整数分路"), [&](Solution&, Workflow& workflow, Node& draft) -> Check {
            auto configured = encode_routes(next);
            if (const auto* issue = std::get_if<Diagnostic>(&configured)) { return *issue; }
            set_source_value(draft, "routes", std::get<ConfigValue>(std::move(configured)));
            auto new_targets = targets;
            std::erase_if(workflow.control_links, [&](const ControlLink& link) {
                if (link.source != branch || link.output != port) { return false; }
                if (targets.contains(link.target)) { new_targets.erase(link.target); return false; }
                return true;
            });
            for (const auto& target : new_targets) {
                auto generated = IdFactory::generate<ControlLinkId>();
                if (const auto* issue = std::get_if<Diagnostic>(&generated)) { return *issue; }
                workflow.control_links.push_back({std::get<ControlLinkId>(generated), branch, port, target});
            }
            if (std::ranges::find(next, port, &BranchRoute::id) == next.end()) {
                const auto uses_route = [&](const ControlOutputMapping& e) { return e.source == branch && e.source_output == port; };
                const auto parent = parent_of(workflow, branch);
                const auto* g = group_at(workflow, parent);
                const auto& exports = g ? g->control_exports : workflow.control_exports;
                if (const auto mapping = std::ranges::find_if(exports, uses_route); mapping != exports.end()) {
                    const auto owner = g ? find_node(workflow, *parent)->name : workflow.name;
                    return error(ErrorCode::InvalidControlLink, utf8(QObject::tr("分路已映射到“%1”的公开出口 %2。请先在其公开接口中修改或移除该映射。")
                        .arg(qtext(owner), id_text(mapping->output))));
                }
            }
            return std::monostate{};
        });
    }, selected);
}

void condition_table_settings(QVBoxLayout& basic, const InspectorContext& context,
    const Workflow& flow, const Node& node, const ToolDescriptor& descriptor)
{
    using namespace tools::condition_detection;
    auto rows = std::vector<ConditionRow>{};
    if (const auto* configured = source_value(node, "conditions")) {
        auto parsed = decode_rows(*configured);
        if (const auto* failure = std::get_if<Diagnostic>(&parsed)) {
            basic.addWidget(new QLabel(qtext(failure->message), basic.parentWidget()));
            return;
        }
        rows = std::get<std::vector<ConditionRow>>(std::move(parsed));
    }
    std::map<InputId, const BindingSource*> bound;
    for (const auto& binding : node.bindings) {
        if (const auto* input = std::get_if<InputId>(&binding.target); input && binding.sources.size() == 1) {
            bound.emplace(*input, &binding.sources.front());
        }
    }
    std::map<std::pair<NodeId, OutputId>, MeasurementUnit> output_units;
    std::map<InputId, MeasurementUnit> input_units;
    if (!bound.empty()) {
        for (const auto& [_, output] : outputs_in(flow, context.registry, parent_of(flow, node.id), node.id)) {
            const auto& ref = std::get<OutputReference>(output.source);
            if (const auto* port = std::get_if<OutputId>(&ref.output); port && output.semantics.unit != MeasurementUnit::Unspecified) {
                output_units.emplace(std::make_pair(ref.node, *port), output.semantics.unit);
            }
        }
        for (const auto& [_, input] : binding_choices(context.model.draft(), flow, node.id, context.registry, BindingSourceKind::PublicInput, nullptr)) {
            if (input.semantics.unit != MeasurementUnit::Unspecified) {
                input_units.emplace(std::get<ScopedInputReference>(input.source).input, input.semantics.unit);
            }
        }
    }
    QStringList sources;
    for (const auto& row : rows) {
        const auto found = bound.find(row.id);
        if (found == bound.end()) {
            sources.append(QObject::tr("选择来源…"));
            continue;
        }
        const auto& reference = *found->second;
        auto label = source_text(context.model.draft(), reference);
        if (const auto* ref = std::get_if<OutputReference>(&reference)) {
            label = output_field_label({context.model.draft(), context.registry, &flow, &node}, *ref);
            if (const auto* port = std::get_if<OutputId>(&ref->output)) {
                if (const auto unit = output_units.find({ref->node, *port}); unit != output_units.end()) {
                    label += QStringLiteral(" (%1)").arg(unit_symbol(unit->second));
                }
            }
        } else if (const auto* input = std::get_if<ScopedInputReference>(&reference)) {
            if (const auto unit = input_units.find(input->input); unit != input_units.end()) {
                label += QStringLiteral(" (%1)").arg(unit_symbol(unit->second));
            }
        }
        sources.append(label);
    }
    const auto mode = std::ranges::find(descriptor.parameters, source_key<ParameterId>("judge_mode"), &ParameterDescriptor::id);
    if (mode == descriptor.parameters.end()) { return; }
    const auto id = flow.id;
    const auto selected = node.id;
    condition_settings(basic, std::move(rows), std::move(sources), source_enum(node, "judge_mode", "All") == "Any",
        [context, id, selected, type = mode->type](bool any) {
            if (context.refresh_pending) { return; }
            context.edit_node(id, selected, QObject::tr("修改判断方式"), [&](Solution&, Workflow&, Node& draft) -> Check {
                auto value = ConfigValue::enumeration(type, source_key<EnumMemberId>(any ? "Any" : "All"));
                if (const auto* issue = std::get_if<Diagnostic>(&value)) { return *issue; }
                set_source_value(draft, "judge_mode", std::get<ConfigValue>(std::move(value)));
                return std::monostate{};
            });
        },
        [context, id, selected](const std::vector<ConditionRow>& next, std::optional<InputId> clear_binding) {
            if (context.refresh_pending) { return false; }
            return context.edit_node(id, selected, QObject::tr("编辑判断条件"), [&](Solution&, Workflow&, Node& draft) -> Check {
                auto value = encode_rows(next);
                if (const auto* issue = std::get_if<Diagnostic>(&value)) { return *issue; }
                set_source_value(draft, "conditions", std::get<ConfigValue>(std::move(value)));
                if (clear_binding) { replace_binding(draft, *clear_binding, std::nullopt); }
                return std::monostate{};
            });
        },
        [context, id, selected](InputId input) { choose_condition_source(context, id, selected, input); });

}

void output_settings(QVBoxLayout& basic, QVBoxLayout& render, QVBoxLayout& layers, QVBoxLayout& storage, const InspectorContext& context,
    const Workflow& flow, const Node& node, const ToolDescriptor& descriptor)
{
    OutputEditorActions actions;
    actions.input = [&](QFormLayout& form, const InputDescriptor& field) {
        if (field.id.text() == "trigger") {
            auto* quick = new QComboBox(form.parentWidget());
            quick->setObjectName("outputTriggerSource");
            quick->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            quick->setMinimumContentsLength(8);
            quick->addItem(QObject::tr("选择节点结果、公开输入或变量…"));
            Choices<TypedSource> choices;
            for (const auto kind : {BindingSourceKind::RunOutput,BindingSourceKind::PublicInput,BindingSourceKind::GlobalRead}) {
                for (const auto& option : binding_choices(context.model.draft(),flow,node.id,context.registry,kind,nullptr)) {
                    const auto& type = option.second.type;
                    if (type != field.type && type.kind() != TypeKind::String && type.kind() != TypeKind::Int64) { continue; }
                    quick->addItem(option.first + QStringLiteral(" · ") + type_text(type));
                    choices.push_back(option);
                }
            }
            const auto type_field = std::ranges::find_if(descriptor.parameters,[](const auto& p){return p.id.text()=="trigger_source_type";});
            if (type_field != descriptor.parameters.end()) {
                QObject::connect(quick,&QComboBox::activated,quick,[context,options=std::move(choices),
                    field_type=type_field->type,flow_id=flow.id,node_id=node.id,input=field.id](int row) {
                    if (row <= 0 || row > static_cast<int>(options.size())) { return; }
                    const auto& source = options[row-1].second;
                    const auto kind = source.type.kind();
                    const auto name = kind == TypeKind::Int64 ? "Integer" : kind == TypeKind::String ? "String" : "Judgement";
                    context.edit_node(flow_id,node_id,QObject::tr("订阅触发变量"),[&](Solution&,Workflow&,Node& target)->Check {
                        auto configured = ConfigValue::enumeration(field_type,source_key<EnumMemberId>(name));
                        if (auto* error = std::get_if<Diagnostic>(&configured)) { return *error; }
                        set_source_value(target,"trigger_source_type",std::get<ConfigValue>(std::move(configured)));
                        replace_binding(target,input,Binding{input,{source.source}});
                        return std::monostate{};
                    });
                });
            }
            form.addRow(QObject::tr("订阅触发来源"),quick);
            const auto actual = specialize_tool(descriptor, node);
            const auto found = std::ranges::find(actual.inputs, field.id, &InputDescriptor::id);
            if (found != actual.inputs.end()) {
                auto typed = *found;
                typed.display_name = field.display_name;
                binding_row(form, form.parentWidget(), context, flow, node, typed);
            }
            return;
        }
        binding_row(form, form.parentWidget(), context, flow, node, field);
    };
    actions.parameter = [&](QFormLayout& form, const ParameterDescriptor& field) {
        const auto binding = std::ranges::find(node.bindings, BindingTarget{field.id}, &Binding::target);
        if (field.id.text() == "text") {
            auto* row = new QHBoxLayout;
            const auto* current = source_value(node,"text");
            const auto initial = current && current->as_string() ? qtext(*current->as_string()) : QString{};
            auto* content = action(form.parentWidget(), QObject::tr("编辑多行文字…"), "outputMultilineText",
                [context,id=flow.id,selected=node.id,initial] {
                    bool ok = false;
                    const auto text = QInputDialog::getMultiLineText(context.owner, QObject::tr("渲染文字"),
                        QObject::tr("内容"), initial, &ok);
                    if (!ok) { return; }
                    context.edit_node(id,selected,QObject::tr("设置渲染文字"),[&](Solution&,Workflow&,Node& target) -> Check {
                        auto stored = ConfigValue::string(utf8(text));
                        if (auto* error = std::get_if<Diagnostic>(&stored)) { return *error; }
                        set_source_value(target,"text",std::get<ConfigValue>(std::move(stored)));
                        return std::monostate{};
                    });
                });
            content->setToolTip(initial);
            row->addWidget(content);
            const QString caption = binding == node.bindings.end() || binding->sources.empty() ? QObject::tr("绑定来源…")
                : button_text(source_text(context.model.draft(), binding->sources.front()));
            auto* bind = action(form.parentWidget(),caption,"editBinding",[context,id=flow.id,selected=node.id,field]{
                open_binding(context,id,selected,field);
            });
            bind->setProperty("bindingTarget",id_text(field.id));
            row->addWidget(bind);
            form.addRow(qtext(field.display_name),row);
            return;
        }
        if (field.id.text() == "trigger_source_type") {
            auto* types = new QComboBox(form.parentWidget());
            types->setObjectName("output_trigger_source_type");
            const auto& members = field.type.enum_members();
            for (const auto& member : members) {
                const auto key = id_text(member.id);
                types->addItem(key == "Integer" ? QObject::tr("整数（0＝NG，1＝OK）") : key == "String"
                    ? QObject::tr("字符串（OK / NG）") : QObject::tr("检测判定"), key);
            }
            types->setCurrentIndex(types->findData(qtext(source_enum(node,"trigger_source_type","Judgement"))));
            QObject::connect(types,&QComboBox::currentIndexChanged,types,[types,context,id=flow.id,selected=node.id,field](int row) {
                if (row < 0) { return; }
                context.edit_node(id,selected,QObject::tr("选择触发变量类型"),[&](Solution&,Workflow&,Node& target) -> Check {
                    auto value = ConfigValue::enumeration(field.type,source_key<EnumMemberId>(utf8(types->itemData(row).toString())));
                    if (auto* error = std::get_if<Diagnostic>(&value)) { return *error; }
                    set_source_value(target,"trigger_source_type",std::get<ConfigValue>(std::move(value)));
                    replace_binding(target, source_key<InputId>("trigger"), {});
                    return std::monostate{};
                });
            });
            form.addRow(qtext(field.display_name),types);
            return;
        }
        if (field.binding.allowed_sources == std::vector{BindingSourceKind::Constant}) {
            if (field.type.kind() == TypeKind::Bool) {
                const std::string name(field.id.text());
                const bool fallback = field.default_value && field.default_value->as_bool() && *field.default_value->as_bool();
                auto* toggle = checkbox(form.parentWidget(),source_flag(node,name,fallback),name.c_str(),
                    [context,id=flow.id,selected=node.id,name](bool value) {
                        return context.edit_node(id,selected,QObject::tr("设置输出图像"),[&](Solution&,Workflow&,Node& target) -> Check {
                            set_source_value(target,name,ConfigValue::boolean(value));
                            return std::monostate{};
                        });
                    });
                toggle->setObjectName(QStringLiteral("output_") + id_text(field.id));
                toggle->setAccessibleName(qtext(field.display_name));
                form.addRow(qtext(field.display_name),toggle);
                return;
            }
            if (auto* value = constant_field(form.parentWidget(), context, flow.id, node.id, field,
                binding == node.bindings.end() ? nullptr : &*binding)) {
                auto* control = value->focusProxy();
                control->setObjectName(QStringLiteral("output_") + id_text(field.id));
                control->setAccessibleName(qtext(field.display_name));
                if (auto* choices = qobject_cast<QComboBox*>(control); choices && field.type.kind() == TypeKind::Enum) {
                    const auto& members = field.type.enum_members();
                    static const QHash<QString,QString> labels{{"All","全部保存"},{"OK","OK 时保存"},{"NG","NG 时保存"},
                        {"None","无"},{"Sequence","序号"},{"Time","时间"},{"Stop","停止存储"},{"Overwrite","覆盖存储"},
                        {"Original","原图尺寸"},{"Display","界面尺寸"},{"Custom","自定义倍率"},
                        {"Eight","8 连通线"},{"Four","4 连通线"},{"Antialias","抗锯齿线"}};
                    for (int index=0; index<choices->count() && static_cast<std::size_t>(index)<members.size(); ++index) {
                        const auto key = id_text(members[index].id);
                        const auto label = key == "None" && field.id.text() == "save_condition" ? QObject::tr("不保存") : labels.value(key,key);
                        if (label != key) { choices->setItemText(index,label); }
                    }
                }
                form.addRow(qtext(field.display_name), value);
                return;
            }
        }
        binding_row(form, form.parentWidget(), context, flow, node, field);
    };
    actions.directory = [&](QFormLayout& form, const ResourceRequirement& slot, const QString& label) {
        resource_row(form, form.parentWidget(), context, flow, node, slot, label);
    };
    actions.select_credential = [context,id=flow.id,selected=node.id](const std::string& key) {
        context.edit_node(id, selected, QObject::tr("关联 FTP 凭据"), [&](Solution&, Workflow&, Node& target) -> Check {
            auto value = ConfigValue::string(key);
            if (auto* error = std::get_if<Diagnostic>(&value)) { return *error; }
            set_source_value(target,"ftp_credential",std::get<ConfigValue>(std::move(value)));
            return std::monostate{};
        });
    };
    actions.toggle_item = [context,id=flow.id,selected=node.id](const InputId& input, const OutputReference& source, bool enabled) {
        context.edit_node(id, selected, QObject::tr("选择前项显示结果"), [&](Solution&, Workflow&, Node& target) -> Check {
            const auto old = std::ranges::find(target.bindings, BindingTarget{input}, &Binding::target);
            Binding next = old == target.bindings.end()
                ? Binding{input, {}, BindingCardinality::MultipleSources, ConversionKind::Exact,
                    {{MissingReason::ConditionNotMet, MissingReason::NotSelected, MissingReason::Disabled, MissingReason::ToolDidNotProduce}}}
                : *old;
            const auto member = std::ranges::find(next.sources, BindingSource{source});
            if (enabled && member == next.sources.end()) { next.sources.emplace_back(source); }
            if (!enabled && member != next.sources.end()) { next.sources.erase(member); }
            replace_binding(target, input, next.sources.empty() ? std::nullopt : std::optional{std::move(next)});
            return std::monostate{};
        });
    };
    actions.style = [context,id=flow.id,selected=node.id](const InputId& input,const OutputReference& source,const DisplayItemStyle& style) {
        context.edit_node(id,selected,QObject::tr("设置前项样式"),[&](Solution&,Workflow&,Node& target) -> Check {
            auto entry = std::ranges::find_if(target.display_styles,[&](const auto& value) { return value.item == input && value.source == source; });
            if (entry == target.display_styles.end()) { target.display_styles.push_back({input,source,style}); }
            else { entry->style = style; }
            return std::monostate{};
        });
    };
    const auto& solution = context.model.draft();
    if (source_flag(node, "save_enabled")) {
        QStringList summary;
        if (source_flag(node, "trigger_enabled")) {
            auto condition = source_enum(node, "save_condition", "All");
            const auto name = condition == "All" ? QObject::tr("全部") : condition == "None" ? QObject::tr("不保存") : qtext(condition);
            const auto trigger = std::ranges::find(node.bindings, BindingTarget{source_key<InputId>("trigger")}, &Binding::target);
            const auto source = trigger != node.bindings.end() && !trigger->sources.empty()
                ? source_text(solution, trigger->sources.front()) : QObject::tr("待绑定");
            summary << (condition == "None" ? name : QObject::tr("触发 · %1 · %2").arg(source, name));
        } else { summary << QObject::tr("每次运行存图"); }
        if (!solution.image_archive) {
            for (const auto& resource : node.resources) {
                const auto slot = resource.slot.text();
                if (!(slot.starts_with("original_") && source_flag(node, "save_original"))
                    && !(slot.starts_with("rendered_") && source_flag(node, "save_rendered"))) { continue; }
                const auto it = std::ranges::find(solution.resources, resource.resource.id, &ResourceDefinition::id);
                if (it == solution.resources.end()) { continue; }
                const auto* directory = std::get_if<OutputPathResource>(&it->location);
                if (!directory) { continue; }
                const auto path = qtext(directory->directory.path);
                if (!summary.contains(path)) { summary << path; }
            }
        }
        auto* description = new QLabel(summary.join(u'\n'), storage.parentWidget());
        description->setWordWrap(true);
        description->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        description->setTextFormat(Qt::PlainText);
        description->setTextInteractionFlags(Qt::TextSelectableByKeyboard | Qt::TextSelectableByMouse);
        storage.addWidget(description);
    }
    image_output_settings(basic, render, layers, storage, solution, flow, node, context.registry, descriptor, actions);
}

void shield_field(QFormLayout& form, const InspectorContext& context, const Workflow& flow, const Node& node,
    const ParameterId& field)
{
    // The image-mode descriptor accepts an optional region in the execution
    // snapshot. Edit the original field so switching back retains its type.
    const auto* catalog = metadata(context.registry, node);
    const auto stored = std::ranges::find(catalog->parameters, field, &ParameterDescriptor::id);
    if (stored == catalog->parameters.end()) { return; }
    auto* draw = action(form.parentWidget(), QObject::tr("绘制屏蔽区…"), "editRegion",
        [context, id = flow.id, selected = node.id, target = *stored] { open_binding(context, id, selected, target, true); });
    draw->setProperty("bindingTarget", id_text(field));
    draw->setProperty("bindingIsParameter", true);
    const auto prior = std::ranges::find(node.bindings, BindingTarget{field}, &Binding::target);
    draw->setEnabled(prior == node.bindings.end() || source_value(node, field.text()));
    draw->setAccessibleName(QObject::tr("绘制屏蔽区"));
    if (!draw->isEnabled()) { draw->setToolTip(QObject::tr("检测区域已绑定外部来源，可在下方继承屏蔽区。")); }
    form.addRow(draw);
}

QString pixel_format_text(PixelFormat format)
{
    QString channels;
    switch (format.order) {
    case ChannelOrder::Mono: channels = QStringLiteral("Mono"); break;
    case ChannelOrder::RGB: channels = QStringLiteral("RGB"); break;
    case ChannelOrder::BGR: channels = QStringLiteral("BGR"); break;
    case ChannelOrder::RGBA: channels = QStringLiteral("RGBA"); break;
    case ChannelOrder::BGRA: channels = QStringLiteral("BGRA"); break;
    }
    switch (format.depth) {
    case PixelDepth::UInt8: return channels + (format.order == ChannelOrder::RGB ? QStringLiteral("24") : QStringLiteral("8"));
    case PixelDepth::UInt16: return channels + QStringLiteral("16");
    case PixelDepth::Float32: return channels + QStringLiteral(" Float32");
    case PixelDepth::Float64: return channels + QStringLiteral(" Float64");
    }
    return {};
}

class InputFormatLabel final : public QLabel {
public:
    InputFormatLabel(QWidget* owner, const ToolDescriptor& tool, const std::optional<ImageHandle>& image)
        : QLabel(owner), formats_(tool.image_formats)
    {
        setObjectName("blobInputFormat");
        setTextFormat(Qt::PlainText);
        setWordWrap(true);
        QStringList names;
        for (const auto format : formats_) { names << pixel_format_text(format); }
        supported_ = names.isEmpty() ? tr("未声明输入格式") : tr("支持 %1").arg(names.join(QStringLiteral("、")));
        const auto* input = preview_image_input(tool);
        if (!input) {
            setText(supported_ + tr(" · 多路输入未指定参考图，可在预览中选择"));
            return;
        }
        has_reference_ = true;
        if (std::ranges::count_if(tool.inputs, [&](const auto& port) { return is_preview_image_input(tool, port); }) > 1) {
            const auto port = std::ranges::find(tool.inputs, *input, &InputDescriptor::id);
            if (port != tool.inputs.end()) { reference_ = qtext(port->display_name) + QStringLiteral(" · "); }
        }
        set_image(image);
    }

    void set_image(const std::optional<ImageHandle>& image)
    {
        if (!has_reference_) { return; }
        if (!image) { setText(supported_ + tr(" · 尚无当前输入")); return; }
        const auto actual = tr("%1 · %2 × %3").arg(pixel_format_text(image->format())).arg(image->width()).arg(image->height());
        const bool accepted = std::ranges::find(formats_, image->format()) != formats_.end();
        setText(reference_ + actual + (accepted ? QString{} : tr(" · 格式不支持，%1").arg(supported_)));
    }
private:
    std::vector<PixelFormat> formats_;
    bool has_reference_{};
    QString supported_;
    QString reference_;
};

QString preview_value(const std::optional<NodeResult>& result, const std::optional<NodeId>& selected, OutputId port)
{
    const auto* slot = result && result->data().identity.invocation.node == selected ? result->output(port) : nullptr;
    const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    if (value && value->optional_value()) { value = value->optional_value(); }
    if (value && value->as_int64()) { return QString::number(*value->as_int64()); }
    if (value && value->as_float64()) { return QString::number(*value->as_float64()); }
    if (value && value->as_string()) { return qtext(*value->as_string()); }
    return QObject::tr("待执行");
}

void technical_details(QVBoxLayout& page, const char* name, const QString& text)
{
    auto* panel = new QWidget(page.parentWidget());
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* toggle = new QToolButton(panel);
    toggle->setText(QObject::tr("技术详情"));
    toggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    toggle->setArrowType(Qt::RightArrow);
    toggle->setCheckable(true);
    layout->addWidget(toggle, 0, Qt::AlignLeft);
    auto* details = new QPlainTextEdit(panel);
    details->setObjectName(QString::fromLatin1(name));
    details->setAccessibleName(toggle->text());
    details->setReadOnly(true);
    details->setPlainText(text);
    details->setMaximumHeight(details->fontMetrics().lineSpacing() * 6 + 12);
    details->hide();
    layout->addWidget(details);
    QObject::connect(toggle, &QToolButton::toggled, details, [toggle, details](bool open) {
        toggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
        details->setVisible(open);
    });
    page.addWidget(panel);
    panel->setVisible(!text.isEmpty());
}

void binding_details(QVBoxLayout& page, const Workflow& flow, const Node& node)
{
    QStringList rows;
    for (const auto& binding : node.bindings) {
        const auto* input = std::get_if<InputId>(&binding.target);
        if (!input) { continue; }
        for (const auto& source : binding.sources) {
            if (const auto* output = std::get_if<OutputReference>(&source)) {
                const auto* producer = find_node(flow, output->node);
                rows << QStringLiteral("%1 ← %2 · %3 · %4").arg(id_text(*input),
                    producer ? qtext(producer->name) : QObject::tr("来源缺失"),
                    QString::fromStdString(output->node.to_string()), output_text(output->output));
            } else if (const auto* ref = std::get_if<ScopedInputReference>(&source)) {
                rows << QObject::tr("%1 ← 流程输入 · %2").arg(id_text(*input), id_text(ref->input));
            }
        }
    }
    for (const auto& link : flow.control_links) {
        if (link.source != node.id || !link.output) { continue; }
        const auto* target = find_node(flow, link.target);
        rows << QStringLiteral("%1 → %2 · %3").arg(id_text(*link.output),
            target ? qtext(target->name) : QObject::tr("目标缺失"), QString::fromStdString(link.target.to_string()));
    }
    if (!rows.isEmpty()) { technical_details(page, "moduleBindingDetails", rows.join(u'\n')); }
}

// Use only values captured for this invocation, even if the draft has since changed.
QString call_summary(const RunHandle& run, const NodeResult& result, const ToolRegistry& registry)
{
    const auto& call = result.data();
    const auto* flow = find_workflow(run.request().snapshot().solution(), call.identity.run.workflow);
    const auto* node = flow ? find_node(*flow, call.identity.invocation.node) : nullptr;
    if (!node || run.identity() != call.identity.run) { return {}; }
    if (call.status != ExecutionStatus::Succeeded) {
        auto text = execution_status_text(call.status);
        if (!call.diagnostics.empty()) { text += QStringLiteral(" · ") + run_diagnostic_text(call.diagnostics.front()); }
        return text;
    }
    if (is_integer_branch(node)) { return integer_branch_result_text(result, *flow, *node, false); }
    const auto value = [&](std::string_view id) -> const DataValue* {
        const auto* slot = result.output(source_key<OutputId>(id));
        return slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    };
    if (is_image_output(node)) {
        const auto rendering = value("image") ? QObject::tr("已发布渲染图") : QObject::tr("未发布渲染图");
        QStringList files;
        for (const auto id : {"original_name", "rendered_name", "big_file_path"}) {
            const auto* item = value(id);
            if (item && item->as_string()) { files.append(qtext(*item->as_string())); }
        }
        const auto storage = !files.isEmpty() ? files.join(QStringLiteral("、"))
            : !source_flag(*node, "save_enabled") ? QObject::tr("未启用")
                                                 : QObject::tr("本次无归档文件，请核对触发条件与存图间隔");
        return QObject::tr("输出 · %1\n存图 · %2").arg(rendering, storage);
    }
    if (!is_blob_analysis(node)) { return {}; }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    const auto* tool = metadata(registry, *node);
    if (!progress || !tool) { return {}; }
    const auto invocation = std::ranges::find(progress->nodes, std::optional{call.identity.invocation}, &RunNodeProgress::invocation);
    if (invocation == progress->nodes.end()) { return {}; }
    const auto limit = [&](const std::string& key) -> std::optional<double> {
        const auto id = source_key<ParameterId>(key);
        const auto& bindings = invocation->bindings;
        const auto trace = std::ranges::find(bindings, BindingTarget{id}, &RunBindingTrace::target);
        if (trace != bindings.end()) {
            if (const auto* n = std::get_if<std::int64_t>(&trace->numeric_value)) { return static_cast<double>(*n); }
            if (const auto* n = std::get_if<double>(&trace->numeric_value)) { return *n; }
        }
        const auto* fixed = source_value(*node, key);
        if (!fixed && std::ranges::find(node->bindings, BindingTarget{id}, &Binding::target) == node->bindings.end()) {
            const auto field = std::ranges::find(tool->parameters, id, &ParameterDescriptor::id);
            if (field != tool->parameters.end() && field->default_value) { fixed = &*field->default_value; }
        }
        if (fixed && fixed->as_int64()) { return static_cast<double>(*fixed->as_int64()); }
        if (fixed && fixed->as_float64()) { return *fixed->as_float64(); }
        return {};
    };
    QStringList lines;
    const auto verdict = call.judgement == Judgement::OK ? QStringLiteral("OK")
        : call.judgement == Judgement::NG ? QStringLiteral("NG") : QObject::tr("未判定");
    lines << QObject::tr("本模块 · %1").arg(verdict);
    const auto metric = [&](const std::string& key, const char* output, const QString& title) {
        const auto* measured = value(output);
        if (!measured || (!measured->as_int64() && !measured->as_float64())) { return; }
        const auto actual = measured->as_int64() ? static_cast<double>(*measured->as_int64()) : *measured->as_float64();
        auto line = QObject::tr("%1 %2").arg(title, shared_value_text(*measured));
        if (source_flag(*node, key + "_enabled")) {
            const auto lo = limit(key + "_min");
            const auto hi = limit(key + "_max");
            if (lo && hi) {
                line += QObject::tr(" · 范围 %1–%2 · %3").arg(*lo, 0, 'g', 15).arg(*hi, 0, 'g', 15)
                    .arg(*lo <= actual && actual <= *hi ? QStringLiteral("OK") : QStringLiteral("NG"));
            } else { line += QObject::tr(" · 本次范围不可用"); }
        } else { line += QObject::tr(" · 未启用判断"); }
        lines << line;
    };
    const bool eligible = source_enum(*node, "judge_count_source", "Eligible") == "Eligible";
    metric("judge_count", eligible ? "eligible_count" : "count", eligible ? QObject::tr("截断前数量") : QObject::tr("实际输出数量"));
    metric("judge_total_area", "total_area", QObject::tr("总面积（px²）"));
    return lines.join(u'\n');
}

void parameter_section(QVBoxLayout& page, const ConfigSectionSpec& part, const InspectorContext& context,
    const Workflow& flow, const Node& node, const ToolDescriptor& active, bool& expanded)
{
    auto* form = part.disclosure.isEmpty() ? new QFormLayout(section(page, part.title))
        : collapsible_form(page, part.title, part.disclosure.toLatin1().constData(), expanded);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    auto* owner = form->parentWidget();
    const auto input = [&](const InputId& id) {
        const auto port = std::ranges::find(active.inputs, id, &InputDescriptor::id);
        if (port != active.inputs.end()) { binding_row(*form, owner, context, flow, node, *port); }
    };
    for (const auto& id : part.inputs) { input(id); }
    if (part.kind == ConfigSection::ImageInput) {
        form->addRow(QObject::tr("输入格式"), new InputFormatLabel(owner, active, context.inspector->roi_input(node.id)));
    } else if (part.kind == ConfigSection::Judgement && is_blob_analysis(&node)) {
        auto* description = new FormNote(owner);
        description->set_note(QObject::tr("规则影响判定，保留输出目标。修改后请重跑。"));
        form->addRow(description);
    }
    for (const auto& hint : part.fields) {
        const auto field = std::ranges::find(active.parameters, hint.id, &ParameterDescriptor::id);
        if (field == active.parameters.end()) { continue; }
        const bool primary = active.region_inputs && active.region_inputs->region == field->id;
        if (primary && active.region_inputs->mask_image) {
            input(*active.region_inputs->mask_image);
            shield_field(*form, context, flow, node, field->id);
        } else {
            binding_row(*form, owner, context, flow, node, *field, &hint);
        }
    }
    if (part.kind == ConfigSection::Region && active.region_inputs) {
        if (const auto& shields = active.region_inputs->shields) { input(*shields); }
        if (const auto& placement = active.region_inputs->placement) { input(*placement); }
    }
    if (part.kind == ConfigSection::Resources || part.kind == ConfigSection::Region) {
        for (const auto& slot : active.resources) {
            const bool region_mask = active.region_inputs && active.region_inputs->mask_resource == slot.slot;
            if (region_mask != (part.kind == ConfigSection::Region)) { continue; }
            resource_row(*form, owner, context, flow, node, slot,
                slot.kind == ResourceKind::Mask ? QObject::tr("掩膜资源") : QString{});
        }
    }
}

void runtime_defaults(QVBoxLayout& page, const InspectorContext& context, const Workflow& flow,
    const Node& node, const ToolDescriptor& tool, const ToolDescriptor& active)
{
    const auto fields = reset_fields(tool, active);
    if (fields.empty()) { return; }
    auto* reset = action(page.parentWidget(), QObject::tr("恢复运行参数默认值"), "resetRunParameters",
        [context, id = flow.id, selected = node.id] { reset_parameters(context, id, selected); });
    reset->setEnabled(std::ranges::any_of(fields, [&](const auto& field) {
        return std::ranges::find(node.bindings, BindingTarget{field}, &Binding::target) != node.bindings.end();
    }));
    reset->setToolTip(QObject::tr("包含当前隐藏的算法参数，保留无默认值的参数、ROI、判定和显示设置。"));
    page.addWidget(reset, 0, Qt::AlignRight);
}

void output_help(QVBoxLayout& page, const std::vector<OutputDescriptor>& outputs)
{
    auto* list = section(page, QObject::tr("输出端口说明"));
    auto* form = new QFormLayout(list);
    for (const auto& out : outputs) {
        auto* type = new QLabel(type_text(out.type), list);
        type->setToolTip(qtext(out.id.text()));
        form->addRow(display_field(qtext(out.display_name)), type);
    }
}

struct PortName {
    std::string id;
    std::string display;
};

std::optional<PortName> port_name(QWidget* owner, QString title, std::optional<PortName> existing = std::nullopt)
{
    QDialog dialog(owner);
    dialog.setWindowTitle(std::move(title));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* key = new QLineEdit(&dialog);
    key->setObjectName(QStringLiteral("publicPortId"));
    key->setPlaceholderText(QObject::tr("例如 score"));
    auto* name = new QLineEdit(&dialog);
    name->setObjectName(QStringLiteral("publicPortName"));
    if (existing) {
        key->setText(qtext(existing->id));
        key->setReadOnly(true);
        name->setText(qtext(existing->display));
    }
    form->addRow(QObject::tr("端口 ID"), key);
    form->addRow(QObject::tr("显示名称"), name);
    layout->addLayout(form);
    auto* feedback = new QLabel(&dialog);
    feedback->setWordWrap(true);
    feedback->hide();
    layout->addWidget(feedback);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        if (const auto checked = SchemaIdFactory::parse<SchemaId>(utf8(key->text()));
            std::holds_alternative<Diagnostic>(checked)) {
            feedback->setText(QObject::tr("端口 ID 格式无效，请使用如 score 的标识。"));
            feedback->show();
            key->setFocus();
            key->selectAll();
            return;
        }
        dialog.accept();
    });
    if (dialog.exec() != QDialog::Accepted) { return std::nullopt; }
    auto id = utf8(key->text());
    return PortName{std::move(id), utf8(name->text().isEmpty() ? key->text() : name->text())};
}

struct PortType {
    DataType type;
    ValueSemantics semantics;
};

Choices<PortType> input_types(const ToolRegistry& registry)
{
    Choices<PortType> types;
    for (const auto type : {DataType::boolean(), DataType::integer(), DataType::real(), DataType::string(),
        DataType::binary(), DataType::image(), DataType::resource_reference()}) {
        types.emplace_back(type_text(type), PortType{type, {}});
    }
    const auto append = [&](const auto& item) {
        const bool known = std::ranges::any_of(types, [&](const auto& choice) {
            return choice.second.type == item.type && choice.second.semantics == item.semantics;
        });
        if (!known) {
            types.emplace_back(QStringLiteral("%1 • %2").arg(type_text(item.type), qtext(item.display_name)),
                PortType{item.type, item.semantics});
        }
    };
    for (const auto& tool : registry.descriptors()) {
        for (const auto& parameter : tool.parameters) { append(parameter); }
        for (const auto& input : tool.inputs) { append(input); }
        for (const auto& output : tool.outputs) { append(output); }
    }
    return types;
}

template<class Change>
bool edit_boundary(const InspectorContext& context, const WorkflowId& flow, const std::optional<NodeId>& scope,
    const QString& title, const Change& change)
{
    return context.edit_flow(flow, title, [&](Solution& solution, Workflow& workflow) -> Check {
        const auto boundary = boundary_at(workflow, scope);
        return boundary ? change(solution, workflow, *boundary)
            : error(ErrorCode::UnknownTarget, "The public interface no longer exists.");
    });
}

Check next_interface_version(const Solution& solution, const ToolRegistry& registry, PublicInterface& interface)
{
    // Copies may share a published schema. Give the changed shape its own version.
    auto latest = interface.version;
    const auto update = [&](const SchemaId& id, std::uint32_t version) {
        if (id == interface.id) { latest = std::max(latest, version); }
    };
    for (const auto& flow : solution.workflows) {
        update(flow.interface.id, flow.interface.version);
        for (const auto& node : flow.nodes) {
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
                update(group->interface.id, group->interface.version);
            }
        }
    }
    for (const auto& tool : registry.descriptors()) { update(tool.schema.id, tool.schema.version); }
    if (latest == std::numeric_limits<std::uint32_t>::max()) {
        return error(ErrorCode::IdentityExhausted, "The public schema has no available next version.");
    }
    interface.version = latest + 1;
    return std::monostate{};
}

template<class Port>
std::optional<PortName> current_name(const Port* port)
{
    if (!port) { return std::nullopt; }
    return PortName{std::string(port->id.text()), port->display_name};
}

void public_input(const InspectorContext& context, const Workflow& flow, const std::optional<NodeId>& scope,
    const InputDescriptor* existing)
{
    const auto name = port_name(context.owner, QObject::tr("公开输入"), current_name(existing));
    if (!name) { return; }
    const auto id = std::get<InputId>(SchemaIdFactory::parse<InputId>(name->id));
    std::optional<PortType> type;
    if (!existing) {
        type = choose(context.owner, QObject::tr("公开输入"), QObject::tr("类型"), input_types(context.registry));
        if (!type) { return; }
    }
    edit_boundary(context, flow.id, scope, QStringLiteral("Change public input"), [&](Solution& solution, Workflow&, Boundary boundary) -> Check {
        auto& inputs = boundary.interface.inputs;
        const auto current = std::ranges::find(inputs, id, &InputDescriptor::id);
        if (!type && current != inputs.end()) { current->display_name = name->display; return std::monostate{}; }
        if (current != inputs.end()) { return error(ErrorCode::DuplicateSchemaMember, "That public input ID already exists."); }
        if (!type) { return error(ErrorCode::UnknownTarget, "The public input no longer exists."); }
        if (const auto version = next_interface_version(solution, context.registry, boundary.interface);
            std::holds_alternative<Diagnostic>(version)) { return version; }
        BindingPolicy policy{{BindingSourceKind::RunOutput, BindingSourceKind::PublicInput, BindingSourceKind::GlobalRead}};
        if (type->type.kind() != TypeKind::Image && type->type.kind() != TypeKind::RasterMask) {
            policy.allowed_sources.push_back(BindingSourceKind::Constant);
        }
        if (type->type.kind() == TypeKind::ResourceReference) { policy.allowed_sources.push_back(BindingSourceKind::Resource); }
        inputs.push_back({id, name->display, type->type, true, {}, {}, std::move(policy), type->semantics});
        return std::monostate{};
    });
}

void public_output(const InspectorContext& context, const Workflow& flow, const std::optional<NodeId>& scope,
    const OutputDescriptor* existing)
{
    const auto name = port_name(context.owner, QObject::tr("公开输出"), current_name(existing));
    if (!name) { return; }
    const auto id = std::get<OutputId>(SchemaIdFactory::parse<OutputId>(name->id));
    const auto* group = group_at(flow, scope);
    const auto* loop = group && group->loop ? &*group->loop : nullptr;
    const auto& outputs = group ? group->outputs : flow.outputs;
    const auto mapped = std::ranges::find(outputs, id, &OutputMapping::output);
    const auto prior = mapped == outputs.end() ? std::nullopt : std::optional<BindingSource>{mapped->source};
    auto selected = choose_reference(context.owner, outputs_in(flow, context.registry, scope), prior ? &*prior : nullptr,
        [&](BindingSourceKind, const DataType& type, const ValueSemantics& semantics) -> Check {
            if (loop || !existing) { return std::monostate{}; }
            if (type != existing->type) { return error(ErrorCode::TypeMismatch, "The public output requires an exact type match."); }
            return check_semantics(semantics, existing->semantics);
        });
    if (!selected) { return; }
    auto output_type = selected->type;
    std::optional<LoopExport> reduction;
    if (loop) {
        const auto previous = std::ranges::find(loop->exports, id, &LoopExport::output);
        const bool numeric = output_type.kind() == TypeKind::Int64 || output_type.kind() == TypeKind::Float64;
        Choices<LoopExportMode> modes{{QStringLiteral("First"), LoopExportMode::First},
            {QStringLiteral("Last"), LoopExportMode::Last}, {QStringLiteral("Collect"), LoopExportMode::Collect}};
        if (numeric) { modes.emplace_back(QStringLiteral("Sum"), LoopExportMode::Sum); }
        const auto current = previous == loop->exports.end() ? modes.end()
            : std::ranges::find_if(modes, [&](const auto& item) { return item.second == previous->mode; });
        const auto mode = choose(context.owner, QStringLiteral("Loop output"), QStringLiteral("Export mode"),
            modes, current == modes.end() ? 0 : static_cast<std::size_t>(current - modes.begin()));
        if (!mode) { return; }
        reduction.emplace(LoopExport{id, *mode, {}});
        if (*mode == LoopExportMode::Collect) { output_type = DataType::list(output_type); }
        else if (*mode == LoopExportMode::Sum) {
            const auto zero = output_type.kind() == TypeKind::Int64 ? ConfigValue::integer(0)
                : std::get<ConfigValue>(ConfigValue::real(0.0));
            const auto* initial = previous != loop->exports.end() && previous->initial && previous->initial->type() == output_type
                ? &*previous->initial : &zero;
            reduction->initial = edit_constant(context.owner, {context.model.draft(), context.registry}, output_type,
                initial, QStringLiteral("Sum initial value"));
            if (!reduction->initial) { return; }
        } else {
            const Choices<bool> empty{{QStringLiteral("Require an item"), false}, {QStringLiteral("Return None"), true}};
            const auto allow = choose(context.owner, QStringLiteral("Loop output"), QStringLiteral("Empty loop"), empty,
                existing && existing->type == DataType::optional(output_type) ? 1 : 0);
            if (!allow) { return; }
            if (*allow) { output_type = DataType::optional(output_type); }
        }
    }
    auto source = std::get<OutputReference>(std::move(selected->source));
    edit_boundary(context, flow.id, scope, QStringLiteral("Change public output"), [&](Solution& solution, Workflow&, Boundary boundary) -> Check {
        auto& ports = boundary.interface.outputs;
        const auto declaration = std::ranges::find(ports, id, &OutputDescriptor::id);
        if (declaration == ports.end() || declaration->type != output_type
            || (loop && declaration->semantics != selected->semantics)) {
            if (const auto version = next_interface_version(solution, context.registry, boundary.interface);
                std::holds_alternative<Diagnostic>(version)) { return version; }
        }
        if (declaration != ports.end()) {
            if (!existing) { return error(ErrorCode::DuplicateSchemaMember, "That public output ID already exists."); }
            declaration->display_name = name->display;
            if (loop) {
                declaration->type = output_type;
                declaration->semantics = selected->semantics;
            }
        } else {
            ports.push_back({id, name->display, output_type, selected->semantics});
        }
        const auto export_at = std::ranges::find(boundary.outputs, id, &OutputMapping::output);
        if (export_at == boundary.outputs.end()) { boundary.outputs.push_back({id, std::move(source)}); }
        else { export_at->source = std::move(source); }
        if (boundary.loop && reduction) {
            auto& exports = boundary.loop->exports;
            const auto entry = std::ranges::find(exports, id, &LoopExport::output);
            if (entry == exports.end()) { exports.push_back(std::move(*reduction)); }
            else { *entry = std::move(*reduction); }
        }
        return std::monostate{};
    });
}

struct ControlSource {
    NodeId node;
    std::optional<ControlOutputId> outlet;
};

void public_control(const InspectorContext& context, const Workflow& flow, const std::optional<NodeId>& scope,
    const ControlOutputDescriptor* existing)
{
    const auto name = port_name(context.owner, QStringLiteral("Public control outlet"), current_name(existing));
    if (!name) { return; }
    const auto id = std::get<ControlOutputId>(SchemaIdFactory::parse<ControlOutputId>(name->id));
    const auto* group = group_at(flow, scope);
    const auto& exports = group ? group->control_exports : flow.control_exports;
    const auto prior = std::ranges::find(exports, id, &ControlOutputMapping::output);
    Choices<ControlSource> choices;
    std::size_t selected = 0;
    const auto add = [&](QString label, const NodeId& node, std::optional<ControlOutputId> outlet) {
        if (prior != exports.end() && prior->source == node && prior->source_output == outlet) { selected = choices.size(); }
        choices.emplace_back(std::move(label), ControlSource{node, std::move(outlet)});
    };
    for (const auto& node : flow.nodes) {
        if (parent_of(flow, node.id) != scope) { continue; }
        const auto title = QStringLiteral("%1 [%2]").arg(qtext(node.name), short_id(node.id));
        const auto* config = std::get_if<GroupConfiguration>(&node.configuration);
        const auto* tool = metadata(context.registry, node);
        if (!config && !tool) { continue; }
        for (const auto& port : control_ports(node, context.registry)) {
            if (port.id && port.id == node.execution_policy.error_output) { continue; }
            add(QStringLiteral("%1 → %2").arg(title, port.id ? port.name : QStringLiteral("Success")), node.id, port.id);
        }
    }
    const auto source = choose(context.owner, QStringLiteral("Public control outlet"), QStringLiteral("Source outlet"),
        choices, selected);
    if (!source) { return; }
    edit_boundary(context, flow.id, scope, QStringLiteral("Change public control outlet"),
        [&](Solution& solution, Workflow&, Boundary boundary) -> Check {
        auto& declarations = boundary.interface.control_outputs;
        const auto declaration = std::ranges::find(declarations, id, &ControlOutputDescriptor::id);
        if (declaration != declarations.end()) {
            if (!existing) { return error(ErrorCode::DuplicateSchemaMember, "That public control outlet ID already exists."); }
            declaration->display_name = name->display;
        } else {
            if (const auto version = next_interface_version(solution, context.registry, boundary.interface);
                std::holds_alternative<Diagnostic>(version)) { return version; }
            declarations.push_back({id, name->display});
        }
        const auto mapped = std::ranges::find(boundary.controls, id, &ControlOutputMapping::output);
        const ControlOutputMapping mapping{id, source->node, source->outlet};
        if (mapped == boundary.controls.end()) { boundary.controls.push_back(mapping); }
        else { *mapped = mapping; }
        return std::monostate{};
    });
}

enum class BoundaryKind { Input, Output, Control };

void edit_public_port(const InspectorContext& context, const WorkflowId& id, const std::optional<NodeId>& scope,
    BoundaryKind kind, const std::optional<PortId>& port)
{
    const auto* flow = find_workflow(context.model.draft(), id);
    if (!flow) { return; }
    const auto* group = group_at(*flow, scope);
    if (scope && !group) { return; }
    const auto& interface = group ? group->interface : flow->interface;
    switch (kind) {
    case BoundaryKind::Input: {
        const auto existing = port ? std::ranges::find(interface.inputs, std::get<InputId>(*port), &InputDescriptor::id)
            : interface.inputs.end();
        if (!port || existing != interface.inputs.end()) {
            public_input(context, *flow, scope, existing == interface.inputs.end() ? nullptr : &*existing);
        }
        break;
    }
    case BoundaryKind::Output: {
        const auto existing = port ? std::ranges::find(interface.outputs, std::get<OutputId>(*port), &OutputDescriptor::id)
            : interface.outputs.end();
        if (!port || existing != interface.outputs.end()) {
            public_output(context, *flow, scope, existing == interface.outputs.end() ? nullptr : &*existing);
        }
        break;
    }
    case BoundaryKind::Control: {
        const auto existing = port ? std::ranges::find(interface.control_outputs, std::get<ControlOutputId>(*port),
            &ControlOutputDescriptor::id) : interface.control_outputs.end();
        if (!port || existing != interface.control_outputs.end()) {
            public_control(context, *flow, scope, existing == interface.control_outputs.end() ? nullptr : &*existing);
        }
        break;
    }
    }
}

void remove_public_port(const InspectorContext& context, const WorkflowId& flow, const std::optional<NodeId>& scope,
    const PortId& port)
{
    edit_boundary(context, flow, scope, QStringLiteral("Remove public port"),
        [&](Solution& solution, Workflow& edited, Boundary boundary) -> Check {
        if (const auto version = next_interface_version(solution, context.registry, boundary.interface);
            std::holds_alternative<Diagnostic>(version)) { return version; }
        std::visit([&](const auto& id) {
            using Id = std::decay_t<decltype(id)>;
            if constexpr (std::is_same_v<Id, InputId>) {
                std::erase_if(boundary.interface.inputs, [&](const auto& input) { return input.id == id; });
                if (auto* owner = scope ? mutable_node(edited, *scope) : nullptr) {
                    std::erase_if(owner->bindings, [&](const Binding& binding) { return binding.target == BindingTarget{id}; });
                }
            } else if constexpr (std::is_same_v<Id, OutputId>) {
                std::erase_if(boundary.interface.outputs, [&](const auto& output) { return output.id == id; });
                std::erase_if(boundary.outputs, [&](const auto& entry) { return entry.output == id; });
                if (boundary.loop) { std::erase_if(boundary.loop->exports, [&](const LoopExport& item) { return item.output == id; }); }
            } else {
                std::erase_if(boundary.interface.control_outputs, [&](const auto& control) { return control.id == id; });
                std::erase_if(boundary.controls, [&](const auto& entry) { return entry.output == id; });
                if (scope) {
                    std::erase_if(edited.control_links, [&](const ControlLink& link) {
                        return link.source == *scope && link.output == id;
                    });
                }
            }
        }, port);
        return std::monostate{};
    });
}

void edit_loop(const InspectorContext& context, const WorkflowId& workflow, const NodeId& scope)
{
    const auto* flow = find_workflow(context.model.draft(), workflow);
    const auto* group = flow ? group_at(*flow, scope) : nullptr;
    if (!group || !group->loop) { return; }
    const auto& loop = *group->loop;
    QDialog dialog(context.owner);
    dialog.setWindowTitle(QStringLiteral("循环设置"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* step = new QLineEdit(QString::number(loop.step), &dialog);
    step->setObjectName(QStringLiteral("loopStep"));
    auto* inclusive = new QCheckBox(QStringLiteral("包含结束值"), &dialog);
    inclusive->setObjectName(QStringLiteral("loopInclusiveEnd"));
    inclusive->setChecked(loop.inclusive_end);
    auto* interval = new QLineEdit(QString::number(loop.interval_ms), &dialog);
    interval->setObjectName(QStringLiteral("loopInterval"));
    auto* stop = new QComboBox(&dialog);
    stop->setObjectName(QStringLiteral("loopBreakSource"));
    std::vector<std::optional<NodeId>> stops{std::nullopt};
    stop->addItem(QStringLiteral("无"));
    for (const auto& node : flow->nodes) {
        if (parent_of(*flow, node.id) != scope) { continue; }
        stops.push_back(node.id);
        stop->addItem(QStringLiteral("%1 [%2]").arg(qtext(node.name), short_id(node.id)));
        if (loop.break_source == node.id) { stop->setCurrentIndex(stop->count() - 1); }
    }
    form->addRow(QStringLiteral("步长"), step);
    form->addRow(inclusive);
    form->addRow(QStringLiteral("间隔（ms）"), interval);
    form->addRow(QStringLiteral("节点执行成功后退出"), stop);
    layout->addLayout(form);
    close_buttons(dialog, *layout);
    while (dialog.exec() == QDialog::Accepted) {
        bool step_ok{}, interval_ok{};
        const auto step_value = step->text().toLongLong(&step_ok);
        const auto interval_value = interval->text().toLongLong(&interval_ok);
        if (!step_ok || step_value == 0 || !interval_ok || interval_value < 0) {
            warn(&dialog, QStringLiteral("Enter a nonzero integer step and a nonnegative interval in milliseconds."));
            continue;
        }
        const auto break_source = stops.at(static_cast<std::size_t>(stop->currentIndex()));
        if (loop.step == step_value && loop.interval_ms == interval_value && loop.inclusive_end == inclusive->isChecked()
            && loop.break_source == break_source) { return; }
        context.edit_node(workflow, scope, QStringLiteral("Change loop settings"), [&](Solution&, Workflow&, Node& node) -> Check {
            auto& setting = *std::get<GroupConfiguration>(node.configuration).loop;
            setting.step = step_value;
            setting.interval_ms = interval_value;
            setting.inclusive_end = inclusive->isChecked();
            setting.break_source = break_source;
            return std::monostate{};
        });
        break;
    }
}

bool reserved_loop_input(const PortId& port)
{
    const auto* input = std::get_if<InputId>(&port);
    return input && (input->text() == "start" || input->text() == "end" || input->text() == "index");
}

void boundary_controls(QVBoxLayout& panel, const InspectorContext& context, const Workflow& flow,
    const std::optional<NodeId>& scope)
{
    const auto* config = group_at(flow, scope);
    const bool loop = config && config->loop;
    auto* group = section(panel, loop ? QStringLiteral("Loop interface")
        : scope ? QStringLiteral("Group public interface") : QStringLiteral("Workflow public interface"));
    auto* layout = new QVBoxLayout(group);
    if (loop) {
        auto* settings = action(group, QStringLiteral("Loop settings…"), "editLoopSettings",
            [context, id = flow.id, scope] { edit_loop(context, id, *scope); });
        layout->addWidget(settings);
    }
    auto* ports = new QListWidget(group);
    ports->setObjectName(QStringLiteral("publicPorts"));
    ports->setMaximumHeight(150);
    layout->addWidget(ports);
    const auto& interface = config ? config->interface : flow.interface;
    const auto& outputs = config ? config->outputs : flow.outputs;
    const auto& controls = config ? config->control_exports : flow.control_exports;
    std::vector<std::pair<BoundaryKind, PortId>> ids;
    for (const auto& input : interface.inputs) {
        ports->addItem(QStringLiteral("Input • %1 [%2]").arg(qtext(input.display_name), id_text(input.id)));
        ports->item(ports->count() - 1)->setData(Qt::UserRole, id_text(input.id));
        ports->item(ports->count() - 1)->setToolTip(type_text(input.type));
        ids.emplace_back(BoundaryKind::Input, input.id);
    }
    for (const auto& output : interface.outputs) {
        auto label = QStringLiteral("Output • %1 [%2]").arg(qtext(output.display_name), id_text(output.id));
        if (loop) {
            const auto& exports = config->loop->exports;
            const auto item = std::ranges::find(exports, output.id, &LoopExport::output);
            if (item != exports.end()) {
                switch (item->mode) {
                case LoopExportMode::First: label += QStringLiteral(" · First"); break;
                case LoopExportMode::Last: label += QStringLiteral(" · Last"); break;
                case LoopExportMode::Collect: label += QStringLiteral(" · Collect"); break;
                case LoopExportMode::Sum: label += QStringLiteral(" · Sum"); break;
                }
            }
        }
        ports->addItem(label);
        const auto mapping = std::ranges::find(outputs, output.id, &OutputMapping::output);
        const auto target = mapping == outputs.end() ? QStringLiteral("Unmapped") : source_text(context.model.draft(), mapping->source);
        ports->item(ports->count() - 1)->setToolTip(QStringLiteral("%1\n%2").arg(type_text(output.type), target));
        ids.emplace_back(BoundaryKind::Output, output.id);
    }
    for (const auto& control : interface.control_outputs) {
        ports->addItem(QStringLiteral("Control • %1 [%2]").arg(qtext(control.display_name), id_text(control.id)));
        const auto mapping = std::ranges::find(controls, control.id, &ControlOutputMapping::output);
        const auto* source = mapping == controls.end() ? nullptr : find_node(flow, mapping->source);
        auto description = QStringLiteral("Unmapped");
        if (source) {
            const auto outlet = mapping->source_output ? id_text(*mapping->source_output) : QStringLiteral("Success");
            description = QStringLiteral("%1 → %2").arg(qtext(source->name), outlet);
        }
        ports->item(ports->count() - 1)->setToolTip(description);
        ids.emplace_back(BoundaryKind::Control, control.id);
    }
    if (!ids.empty()) { ports->setCurrentRow(0); }
    auto* add = new QHBoxLayout;
    auto* kind = new QComboBox(group);
    kind->setObjectName(QStringLiteral("publicPortKind"));
    kind->addItems({QStringLiteral("Input"), QStringLiteral("Output")});
    if (!loop) { kind->addItem(QStringLiteral("Control outlet")); }
    add->addWidget(kind, 1);
    add->addWidget(action(group, QStringLiteral("Add"), "addPublicPort", [context, flow_id = flow.id, scope, kind] {
        edit_public_port(context, flow_id, scope, static_cast<BoundaryKind>(kind->currentIndex()), std::nullopt);
    }));
    layout->addLayout(add);
    auto* edit = new QHBoxLayout;
    auto* change = action(group, QStringLiteral("Edit"), "editPublicPort", [context, flow_id = flow.id, scope, ports, ids] {
        if (ports->currentRow() < 0) { return; }
        const auto& [kind, port] = ids[static_cast<std::size_t>(ports->currentRow())];
        edit_public_port(context, flow_id, scope, kind, port);
    });
    auto* remove = action(group, QStringLiteral("Remove"), "removePublicPort", [context, flow_id = flow.id, scope, ports, ids] {
        if (ports->currentRow() < 0) { return; }
        remove_public_port(context, flow_id, scope, ids[static_cast<std::size_t>(ports->currentRow())].second);
    });
    const auto update_controls = [ids, loop, change, remove](int index) {
        const bool editable = index >= 0 && static_cast<std::size_t>(index) < ids.size()
            && !(loop && reserved_loop_input(ids[static_cast<std::size_t>(index)].second));
        change->setEnabled(editable);
        remove->setEnabled(editable);
    };
    QObject::connect(ports, &QListWidget::currentRowChanged, group, update_controls);
    update_controls(ports->currentRow());
    edit->addWidget(change);
    edit->addWidget(remove);
    layout->addLayout(edit);
}

} // namespace

QString EditorInspector::active_debug_label() const
{
    const auto* flow = pinned_ ? find_workflow(model_.draft(), pinned_->workflow) : nullptr;
    const auto* node = flow ? find_node(*flow, pinned_->node) : nullptr;
    if (!node || !is_send_data(node)) { return tr("执行本模块"); }
    const auto& solution = model_.draft();
    const auto& config = std::get<ToolConfiguration>(node->configuration);
    QString title = tr("执行发送");
    QString target;
    if (config.send_definition) {
        const auto send = std::ranges::find(solution.send_definitions, *config.send_definition, &SendDefinition::id);
        if (send != solution.send_definitions.end()) {
            const auto device = std::ranges::find(solution.resources, send->device, &ResourceDefinition::id);
            target = device == solution.resources.end() ? tr("目标缺失") : qtext(device->name);
        }
    } else if (!config.shared_targets.empty()) {
        const auto& first = config.shared_targets.front();
        if (const auto* id = std::get_if<QueueId>(&first)) {
            title = tr("执行入队");
            const auto queue = std::ranges::find(solution.queues, *id, &DataQueueDefinition::id);
            if (queue != solution.queues.end()) { target = qtext(queue->name); }
        } else if (const auto* variable = std::get_if<VariableId>(&first)) {
            title = tr("写入变量");
            target = variable_label(solution, *variable);
        }
    }
    if (target.isEmpty()) { return title + tr(" · 待配置目标"); }
    const auto short_name = fontMetrics().elidedText(target, Qt::ElideMiddle, 160).replace("&", "&&");
    return config.shared_targets.size() > 1 ? tr("%1 · %2 等 %3 项").arg(title, short_name).arg(config.shared_targets.size())
                                           : tr("%1 · %2").arg(title, short_name);
}

QString EditorInspector::debug_binding(NodeTarget target, ParameterId parameter) const
{
    const auto* flow = find_workflow(model_.draft(), target.workflow);
    const auto* node = flow ? find_node(*flow, target.node) : nullptr;
    if (!node) { return {}; }
    const auto it = std::ranges::find(node->bindings, BindingTarget{parameter}, &Binding::target);
    if (it == node->bindings.end() || it->sources.empty() || std::holds_alternative<ConfigValue>(it->sources.front())) { return {}; }
    return source_text(model_.draft(), it->sources.front());
}

QWidget* EditorInspector::debug_field(QWidget* owner, NodeTarget target, const ParameterDescriptor& parameter)
{
    const auto* flow = find_workflow(model_.draft(), target.workflow);
    const auto* node = flow ? find_node(*flow, target.node) : nullptr;
    if (!node || parameter.structural) { return nullptr; }
    const auto binding = std::ranges::find(node->bindings, BindingTarget{parameter.id}, &Binding::target);
    const InspectorContext context{model_,scene_,registry_,owner,preview_image_,hash_file_,refresh_pending_,pinned_,
        camera_manager_,communication_manager_,this};
    const auto* tool = metadata(registry_, *node);
    if (!tool) { return nullptr; }
    auto hint = ModuleEditorRegistry::parameter(*tool, parameter.id);
    if (parameter.type.kind() == TypeKind::Bool) { hint.editor = FieldEditor::Toggle; }
    return constant_field(owner, context, target.workflow, target.node, parameter,
        binding == node->bindings.end() ? nullptr : &*binding, &hint, true);
}

void EditorInspector::edit_debug_port(QWidget* owner, WorkflowId id, bool input, int row)
{
    const auto* flow = find_workflow(model_.draft(), id);
    if (!flow) { return; }
    const InspectorContext context{model_,scene_,registry_,owner,preview_image_,hash_file_,refresh_pending_,pinned_,
        camera_manager_,communication_manager_,this};
    if (input) {
        const auto& ports = flow->interface.inputs;
        public_input(context, *flow, {}, row >= 0 && std::size_t(row) < ports.size() ? &ports[row] : nullptr);
    } else {
        const auto& ports = flow->interface.outputs;
        public_output(context, *flow, {}, row >= 0 && std::size_t(row) < ports.size() ? &ports[row] : nullptr);
    }
}

std::optional<PickedOutput> choose_output_field(QWidget* parent, const RoiEditContext& context,
    const workflow::OutputReference* current, const std::function<bool(const core::DataType&)>& accepts)
{
    if (!context.workflow || !context.node) { return {}; }
    const std::optional<BindingSource> prior = current ? std::optional<BindingSource>{*current} : std::nullopt;
    auto choices = binding_choices(context.solution, *context.workflow, context.node->id, context.registry,
        BindingSourceKind::RunOutput, prior ? &*prior : nullptr);
    std::erase_if(choices, [](const auto& item) {
        return !std::holds_alternative<OutputId>(std::get<OutputReference>(item.second.source).output);
    });
    const auto selected = choose_reference(parent, std::move(choices), prior ? &*prior : nullptr,
        [&](BindingSourceKind, const DataType& type, const ValueSemantics&) -> Check {
            if (accepts(type)) { return std::monostate{}; }
            return error(ErrorCode::TypeMismatch, "该类型不能作为区域使用。");
        });
    if (!selected) { return {}; }
    return PickedOutput{std::get<OutputReference>(selected->source), selected->type, selected->semantics};
}

QString output_field_label(const RoiEditContext& context, const workflow::OutputReference& source)
{
    const auto* flow = find_workflow(context.solution, source.workflow);
    const auto* node = flow ? find_node(*flow, source.node) : nullptr;
    QString label = node ? qtext(node->name) : QObject::tr("来源缺失");
    if (node && std::ranges::any_of(flow->nodes, [&](const auto& other) {
            return other.id != node->id && other.name == node->name;
        })) {
        label += QStringLiteral(" [%1]").arg(QString::fromStdString(node->id.to_string()).right(8));
    }
    label += QStringLiteral(" → ");
    QString port_name = output_text(source.output);
    if (const auto* id = std::get_if<OutputId>(&source.output); node && id) {
        std::span<const OutputDescriptor> ports;
        std::optional<ToolDescriptor> specialized;
        if (const auto* group = std::get_if<GroupConfiguration>(&node->configuration)) { ports = group->interface.outputs; }
        else if (const auto* tool = metadata(context.registry, *node)) {
            if (tool->specialize) { specialized = specialize_tool(*tool, *node); tool = &*specialized; }
            ports = tool->outputs;
        }
        const auto port = std::ranges::find(ports, *id, &OutputDescriptor::id);
        if (port != ports.end() && !port->display_name.empty()) { port_name = qtext(port->display_name); }
    }
    label += port_name;
    for (const auto& step : source.selector) {
        if (const auto* field = std::get_if<FieldSelection>(&step)) { label += QStringLiteral(" → ") + binding_field_label(field->field); }
        else if (const auto* fixed = std::get_if<ElementSelection>(&step)) { label += QStringLiteral("[%1]").arg(fixed->index); }
        else { label += QObject::tr("[订阅下标]"); }
    }
    return label;
}

EditorInspector::EditorInspector(ControlGraphModel& model, ControlScene& scene, const core::ToolRegistry& registry,
    QWidget* parent, HashFile hash_file, DeviceManager camera_manager, DeviceManager communication_manager, std::function<void()> resource_manager)
    : QWidget(parent), model_(model), scene_(scene), registry_(registry), hash_file_(std::move(hash_file)),
      camera_manager_(std::move(camera_manager)), communication_manager_(std::move(communication_manager)),
      resource_manager_(std::move(resource_manager)), scroll_(new QScrollArea(this))
{
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    split_ = new QSplitter(Qt::Horizontal, this);
    split_->setChildrenCollapsible(false);
    root->addWidget(split_);
    fields_ = new QWidget(split_);
    // Only the form uses the light parameter surface. The sibling image and ROI views own their palettes.
    auto form_palette = configuration_palette();
    form_palette.setColor(QPalette::Window, QColor(0xf9fafb));
    fields_->setPalette(form_palette);
    fields_->setAutoFillBackground(true);
    right_ = new QVBoxLayout(fields_);
    right_->setContentsMargins(0, 0, 0, 0);
    tabs_ = make_workspace_tab_bar(fields_);
    tabs_->setObjectName(QStringLiteral("moduleConfigTabs"));
    tabs_->setAccessibleName(tr("模块配置页"));
    tabs_->setExpanding(false);
    tabs_->setDrawBase(false);
    tabs_->setStyleSheet(QStringLiteral(R"(
        QTabBar#moduleConfigTabs { background:white; }
        #moduleConfigTabs::tab { color:#4e545c; background:white; border:0; padding:5px 8px; }
        #moduleConfigTabs::tab:hover { background:#fff8ef; }
        #moduleConfigTabs::tab:selected { color:#292c30; background:#fff5e9; font-weight:600; }
        #moduleConfigTabs::tab:disabled { color:#727881; }
    )"));
    right_->addWidget(tabs_);
    scroll_->setWidgetResizable(true);
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setPalette(form_palette);
    scroll_->viewport()->setBackgroundRole(QPalette::Window);
    right_->addWidget(scroll_);
    connect(&scene_, &QGraphicsScene::selectionChanged, this, [this] { if (!pinned_) { queue_refresh(); } });
    connect(&model_, &QtNodes::AbstractGraphModel::modelReset, this, [this] { if (!pinned_) { queue_refresh(); } });
    const auto refresh_branch_links = [this] {
        if (scroll_->widget() && scroll_->widget()->findChild<QTreeWidget*>("branchRoutes")) { queue_refresh(); }
    };
    connect(&model_, &QtNodes::AbstractGraphModel::connectionCreated, this, refresh_branch_links);
    connect(&model_, &QtNodes::AbstractGraphModel::connectionDeleted, this, refresh_branch_links);
    connect(&scene_.undoStack(), &QUndoStack::indexChanged, this, [this] { if (pinned_) { queue_refresh(); } });
    refresh();
}

void EditorInspector::enable_module_preview(std::function<void()> layout_changed)
{
    if (preview_) { return; }
    preview_layout_changed_ = std::move(layout_changed);
    preview_ = new ModulePreview(nullptr, model_);
    // Reserve the parameter pane first. A narrow preview can still pan and zoom.
    preview_->setMinimumWidth(162);
    preview_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    split_->insertWidget(0, preview_);
    preview_->hide();
    split_->setSizes({565, 485});
    if (pinned_) { refresh(); }
}

void EditorInspector::draw_region(const RoiEditContext& context, const RegionDefinition* current,
    std::function<void(RegionDefinition)> commit)
{
    if (!module_preview() || region_editor_ || refresh_pending_) { return; }
    const auto sizes = split_->sizes();
    drawing_ = new ImageView;
    drawing_->setObjectName("roiImageView");
    split_->insertWidget(0, drawing_);
    const auto revision = scene_.undoStack().index();
    const auto target = pinned_;
    region_editor_ = make_roi_editor(fields_, *drawing_, context, current,
        [this, commit = std::move(commit), revision, target](std::optional<RegionDefinition> value) {
            if (!region_editor_) { return; }
            end_region_edit();
            if (value && target == pinned_ && revision == scene_.undoStack().index() && !refresh_pending_) {
                guarded(this, [&] { commit(std::move(*value)); });
            }
        });
    right_->addWidget(region_editor_, 1);
    preview_->hide();
    scroll_->hide();
    tabs_->hide();
    drawing_->show();
    region_editor_->show();
    split_->setSizes({sizes.front(), 0, sizes.back()});
    drawing_->setFocus();
}

void EditorInspector::end_region_edit()
{
    if (!region_editor_) { return; }
    region_editor_->hide();
    region_editor_->deleteLater();
    region_editor_ = nullptr;
    const auto sizes = split_->sizes();
    drawing_->hide();
    drawing_->setParent(this);
    drawing_->deleteLater();
    drawing_ = nullptr;
    scroll_->show();
    tabs_->setVisible(tabs_->count() > 1);
    preview_->show();
    split_->setSizes({sizes.front(), sizes.back()});
}

void EditorInspector::set_preview_image(std::optional<ImageHandle> image)
{
    preview_image_ = std::move(image);
}

std::optional<ImageHandle> EditorInspector::roi_input(const NodeId& node) const
{
    return roi_result_ && roi_result_->invocation.node == node ? roi_input_ : std::nullopt;
}

EditorInspector::RegionOutput EditorInspector::roi_output(const WorkflowId& flow, const NodeId& node) const
{
    if (!roi_result_ || !roi_input_ || roi_result_->run.workflow != flow || roi_result_->invocation.node != node) { return {}; }
    return roi_output_;
}

void EditorInspector::set_roi_preview(const std::optional<NodeResult>& result,
    const std::function<std::optional<ImageHandle>()>& read_input, RegionOutput read_output, bool previous,
    const std::optional<RunHandle>& run)
{
    const auto id = result ? std::optional{result->data().identity} : std::nullopt;
    if (id == roi_result_ && preview_previous_ == previous) { return; }
    preview_previous_ = previous;
    roi_result_ = id;
    roi_input_ = result ? read_input() : std::nullopt;
    roi_output_ = result ? std::move(read_output) : RegionOutput{};
    preview_result_ = result;
    const bool matching = id && id->invocation.node == displayed_node_;
    call_summary_ = run && result ? call_summary(*run, *result, registry_) : QString{};
    if (previous && !call_summary_.isEmpty()) { call_summary_.prepend(tr("此前配置 · 待重跑\n")); }
    if (auto* summary = scroll_->widget() ? scroll_->widget()->findChild<QLabel*>("moduleCallSummary") : nullptr) {
        summary->setText(matching && !call_summary_.isEmpty() ? call_summary_ : tr("暂无对应调用结果"));
    }
    if (auto* table = scroll_->widget() ? scroll_->widget()->findChild<QTableView*>("conditionTable") : nullptr) {
        show_condition_readings(*table, matching ? &*result : nullptr, previous);
    }
    if (auto* label = scroll_->widget() ? dynamic_cast<InputFormatLabel*>(scroll_->widget()->findChild<QLabel*>("blobInputFormat")) : nullptr) {
        label->set_image(matching ? roi_input_ : std::nullopt);
    }
    if (auto* label = findChild<QLabel*>("blobAutomaticThreshold")) {
        label->setText(preview_value(result, displayed_node_, source_key<OutputId>(utf8(label->property("resultPort").toString()))));
    }
}

void EditorInspector::edit_workflow_trigger(QWidget* owner, WorkflowId flow)
{
    edit_trigger({model_, scene_, registry_, owner, preview_image_, hash_file_, refresh_pending_, pinned_, camera_manager_, communication_manager_}, flow);
}

void EditorInspector::pin(std::optional<NodeTarget> target)
{
    if (target == pinned_ && !refresh_pending_) { return; }
    if (target != pinned_) {
        end_region_edit();
        if (preview_) { preview_->clear(); }
        tabs_->setCurrentIndex(0);
    }
    pinned_ = target;
    refresh();
}

void EditorInspector::queue_refresh()
{
    if (refresh_pending_) { return; }
    refresh_pending_ = true;
    QTimer::singleShot(0, this, [this] {
        if (refresh_pending_) { guarded(this, [this] { refresh(); }); }
    });
}

void EditorInspector::set_format_preview_inputs(FormatPreviewInputs inputs)
{
    format_preview_inputs_ = std::move(inputs);
    auto* editor = scroll_->widget() ? scroll_->widget()->findChild<FormattingEditor*>() : nullptr;
    auto* send = scroll_->widget() ? scroll_->widget()->findChild<SendDataEditor*>() : nullptr;
    if ((!editor && !send) || !displayed_node_) { return; }
    const auto flow_id = pinned_ ? std::optional{pinned_->workflow} : model_.workflow_id();
    const auto* flow = flow_id ? find_workflow(model_.draft(), *flow_id) : nullptr;
    const auto* node = flow ? find_node(*flow, *displayed_node_) : nullptr;
    auto values = node && format_preview_inputs_ ? format_preview_inputs_(*flow, *node) : std::vector<FixedToolInput>{};
    if (editor) { editor->set_preview_inputs(std::move(values)); }
    else { send->set_preview_inputs(std::move(values)); }
}

void EditorInspector::set_send_result(std::optional<NodeId> node, QString text, std::optional<DataValue> payload, QString details)
{
    send_result_node_ = node;
    send_result_text_ = std::move(text);
    send_result_details_ = std::move(details);
    send_result_payload_ = std::move(payload);
    auto* bytes = scroll_->widget() ? scroll_->widget()->findChild<QPushButton*>("sendResultBytes") : nullptr;
    if (bytes) { bytes->setVisible(displayed_node_ == node && send_result_payload_.has_value()); }
    auto* result = scroll_->widget() ? scroll_->widget()->findChild<QPlainTextEdit*>("sendResult") : nullptr;
    if (result) {
        const auto message = displayed_node_ == node && !send_result_text_.isEmpty() ? send_result_text_ : tr("暂无本模块的调用回执");
        if (result->toPlainText() != message) { result->setPlainText(message); }
    }
    if (auto* detail = scroll_->widget() ? scroll_->widget()->findChild<QPlainTextEdit*>("sendResultDetails") : nullptr) {
        const auto value = displayed_node_ == node ? send_result_details_ : QString{};
        if (detail->toPlainText() != value) { detail->setPlainText(value); }
        detail->parentWidget()->setVisible(!value.isEmpty());
    }
}

void EditorInspector::refresh()
{
    end_region_edit();
    const bool had_preview = preview_enabled_;
    preview_enabled_ = false;
    active_debug_ = false;
    // Focus-out on the old form may arrive while its widgets are being replaced.
    refresh_pending_ = true;
    const auto refreshed = qScopeGuard([this] { refresh_pending_ = false; });
    const auto selected = scene_.selected_nodes();
    const auto node_id = pinned_ ? std::optional{pinned_->node}
        : selected.size() == 1 ? std::optional{selected.front()} : std::nullopt;
    const bool same_node = node_id && displayed_node_ == node_id;
    QString selected_route;
    FormatSelection format_selection;
    QString send_selection;
    if (same_node && scroll_->widget()) {
        if (const auto* format = scroll_->widget()->findChild<FormattingEditor*>()) { format_selection = format->selection(); }
        if (const auto* send = scroll_->widget()->findChild<SendDataEditor*>()) { send_selection = send->selected_row(); }
        const auto* routes = scroll_->widget()->findChild<QTreeWidget*>("branchRoutes");
        if (routes) {
            selected_route = routes->property("selectedRoute").toString();
            if (selected_route.isEmpty() && routes->currentItem()) { selected_route = routes->currentItem()->data(0, Qt::UserRole).toString(); }
        }
    }
    const int scroll_position = scroll_->verticalScrollBar()->value();
    QString condition_id;
    int condition_row = -1, condition_column = 0, condition_count = 0;
    bool condition_focus = false;
    if (auto* table = scroll_->widget() ? scroll_->widget()->findChild<QTableView*>("conditionTable") : nullptr; same_node && table) {
        const auto index = table->currentIndex();
        condition_count = table->model()->rowCount();
        condition_id = index.data(Qt::UserRole).toString();
        condition_row = index.row();
        condition_column = std::max(0, index.column());
        condition_focus = table->hasFocus() || table->isAncestorOf(QApplication::focusWidget());
    }
    QString focused_binding;
    bool focused_parameter = false;
    if (auto* focused = QApplication::focusWidget(); same_node && focused && isAncestorOf(focused)) {
        for (auto* field = focused; field && field != this; field = field->parentWidget()) {
            if (field->objectName() == QStringLiteral("inlineConstant")) {
                focused_binding = field->property("bindingTarget").toString();
                focused_parameter = field->property("bindingIsParameter").toBool();
                break;
            }
        }
    }
    if (!same_node) { display_sections_ = {}; }
    displayed_node_ = node_id;
    auto content = std::make_unique<QWidget>();
    content->setPalette(fields_->palette());
    auto* layout = new QVBoxLayout(content.get());
    const InspectorContext context{model_, scene_, registry_, this, preview_image_, hash_file_, refresh_pending_, pinned_, camera_manager_, communication_manager_, this};
    const auto flow_id = pinned_ ? std::optional{pinned_->workflow} : model_.workflow_id();
    const auto* flow = flow_id ? find_workflow(model_.draft(), *flow_id) : nullptr;
    tabs_->hide();
    if (flow) {
        const auto* node = node_id ? find_node(*flow, *node_id) : nullptr;
        if (node) {
            if (const auto* group = std::get_if<GroupConfiguration>(&node->configuration)) {
                ModuleEditorSpec spec;
                spec.add(ConfigPage::Basic, tr("基本参数"));
                if (pinned_) {
                    spec.add(ConfigPage::Advanced, tr("高级运行设置"));
                    if (!group->interface.outputs.empty()) { spec.add(ConfigPage::Help, tr("帮助")); }
                }
                ModuleConfigBuilder builder(*tabs_, *layout, spec, same_node);
                auto& basic = builder.page(ConfigPage::Basic);
                node_properties(basic, context, *flow, *node, pinned_ ? &builder.page(ConfigPage::Advanced) : nullptr);
                if (!group->interface.inputs.empty()) {
                    auto* inputs = section(basic, tr("输入"));
                    auto* form = new QFormLayout(inputs);
                    for (const auto& target : group->interface.inputs) {
                        if (group->loop && target.id.text() == "index") { continue; }
                        binding_row(*form, inputs, context, *flow, *node, target);
                    }
                }
                boundary_controls(basic, context, *flow, node->id);
                if (spec.find(ConfigPage::Help)) { output_help(builder.page(ConfigPage::Help), group->interface.outputs); }
            } else if (const auto* tool = metadata(registry_, *node)) {
                auto projected = *node;
                if (std::get<ToolConfiguration>(node->configuration).send_definition) {
                    const auto check = project_named_send(projected, model_.draft());
                    if (const auto* issue = std::get_if<Diagnostic>(&check)) {
                        layout->addWidget(new QLabel(qtext(issue->message), content.get()));
                        projected = *node;
                    }
                }
                const auto active = specialize_tool(*tool, projected);
                const auto spec = ModuleEditorRegistry::describe(active, projected, pinned_.has_value());
                preview_enabled_ = spec.image_preview && pinned_.has_value();
                active_debug_ = spec.active_debug;
                ModuleConfigBuilder builder(*tabs_, *layout, spec, same_node);
                const auto summary = [&](QVBoxLayout& target) {
                    auto* label = new QLabel(target.parentWidget());
                    label->setObjectName("moduleCallSummary");
                    label->setTextFormat(Qt::PlainText);
                    label->setWordWrap(true);
                    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
                    label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
                    label->setText(roi_result_ && roi_result_->invocation.node == node_id && !call_summary_.isEmpty()
                        ? call_summary_ : tr("暂无对应调用结果"));
                    target.addWidget(label);
                };
                builder.populate(spec, [&](QVBoxLayout& page, const ConfigSectionSpec& part) {
                    using enum ConfigSection;
                    switch (part.kind) {
                    case Inputs:
                    case ImageInput:
                    case Resources:
                    case Region:
                    case Parameters:
                    case Judgement: {
                        if (part.kind == ConfigSection::Judgement && spec.registered) { summary(page); }
                        auto [state, inserted] = section_open_.try_emplace(part.disclosure, part.initially_open);
                        if (!same_node && !inserted) { state->second = part.initially_open; }
                        parameter_section(page, part, context, *flow, *node, active, state->second);
                        break;
                    }
                    case ImageSource:
                        image_source_settings(page, context, *flow, *node, *tool);
                        break;
                    case ImageOutput:
                        summary(builder.page(ConfigPage::Storage));
                        output_settings(page, builder.page(ConfigPage::Render), builder.page(ConfigPage::Layers), builder.page(ConfigPage::Storage),
                            context, *flow, *node, *tool);
                        break;
                    case BranchRoutes:
                        summary(page);
                        branch_settings(page, context, *flow, *node, *tool, selected_route);
                        binding_details(page, *flow, *node);
                        break;
                    case ConditionTable:
                        condition_table_settings(page, context, *flow, *node, *tool);
                        binding_details(page, *flow, *node);
                        if (auto* table = page.parentWidget()->findChild<QTableView*>("conditionTable")) {
                            const bool matching = roi_result_ && roi_result_->invocation.node == node_id;
                            show_condition_readings(*table, matching && preview_result_ ? &*preview_result_ : nullptr, preview_previous_);
                        }
                        break;
                    case SendTargets:
                        if (auto* editor = send_settings(page, context, *flow, *node, send_selection, resource_manager_)) {
                            editor->set_preview_inputs(format_preview_inputs_ ? format_preview_inputs_(*flow, *node) : std::vector<FixedToolInput>{});
                        }
                        binding_details(page, *flow, *node);
                        break;
                    case Receipt: {
                        auto* result = new QPlainTextEdit(page.parentWidget());
                        result->setReadOnly(true);
                        result->setAccessibleName(tr("所选调用的发送回执"));
                        result->setObjectName("sendResult");
                        result->setPlainText(send_result_node_ == node->id && !send_result_text_.isEmpty() ? send_result_text_ : tr("暂无本模块的调用回执"));
                        page.addWidget(result);
                        technical_details(page, "sendResultDetails", send_result_node_ == node->id ? send_result_details_ : QString{});
                        auto* bytes = action(page.parentWidget(), tr("查看完整字节…"), "sendResultBytes", [this] {
                            if (displayed_node_ == send_result_node_ && send_result_payload_) { show_binary(this, *send_result_payload_); }
                        });
                        bytes->setVisible(send_result_node_ == node->id && send_result_payload_.has_value());
                        page.addWidget(bytes);
                        break;
                    }
                    case FormatRules:
                        if (auto* editor = formatting_settings(page, context, *flow, *node, format_selection)) {
                            editor->set_preview_inputs(format_preview_inputs_ ? format_preview_inputs_(*flow, *node) : std::vector<FixedToolInput>{});
                        }
                        binding_details(page, *flow, *node);
                        break;
                    case Graphics: {
                        const auto* placement = find_placement(model_.draft(), flow->id, node->id);
                        module_display_settings(page, module_display::config(placement), *node, active,
                            [this, id = flow->id, selected = node->id](QWidget* owner, const auto& prior, bool string) {
                                const auto* current = find_workflow(model_.draft(), id);
                                return current ? choose_display_source(owner, *current, selected, registry_, prior, string) : std::nullopt;
                            },
                            [this](const IndexOutputReference& ref) { return source_text(model_.draft(), index_binding_source(ref)); },
                            [this, id = flow->id, selected = node->id](const ModuleDisplayChange& change) {
                                if (!refresh_pending_) { scene_.edit_module_display(id, selected, change); }
                            }, display_sections_);
                        break;
                    }
                    case Upstream:
                        upstream_display_settings(page, model_.draft(), *flow, *node, registry_,
                            [this, id = flow->id, selected = node->id](const auto& change) {
                                if (!refresh_pending_) { scene_.edit_upstream_display(id, selected, change); }
                            });
                        break;
                    case PreviewValue: {
                        if (!part.result) { break; }
                        auto* label = new QLabel(preview_value(preview_result_, node_id, *part.result), page.parentWidget());
                        label->setProperty("resultPort", id_text(*part.result));
                        label->setObjectName("blobAutomaticThreshold");
                        auto* form = new QFormLayout;
                        form->addRow(part.title, label);
                        page.addLayout(form);
                        break;
                    }
                    case NodeProperties:
                        node_properties(page, context, *flow, *node);
                        if (!spec.registered && active.shared_target) { shared_targets(page, context, *flow, *node, *active.shared_target); }
                        break;
                    case OutputHelp:
                        output_help(page, active.outputs);
                        break;
                    }
                });
                if (spec.find(ConfigPage::Run)) {
                    runtime_defaults(builder.page(ConfigPage::Run), context, *flow, *node, *tool, active);
                } else if (pinned_ && !spec.registered) {
                    runtime_defaults(builder.page(ConfigPage::Basic), context, *flow, *node, *tool, active);
                }
            } else {
                layout->addWidget(new QLabel(tr("当前工具或配置版本不可用。"), content.get()));
                node_properties(*layout, context, *flow, *node);
            }
        } else if (pinned_) {
            layout->addWidget(new QLabel(tr("此模块已从草稿中删除。"), content.get()));
        } else {
            workflow_properties(*layout, context, *flow);
            boundary_controls(*layout, context, *flow, model_.scope());
        }
    } else {
        layout->addWidget(new QLabel(pinned_ ? tr("此模块所属流程已从草稿中删除。") : tr("请添加或选择流程。"), content.get()));
    }
    if (preview_) {
        const bool opening = preview_->isHidden() && preview_enabled_;
        if (had_preview && !preview_enabled_) { preview_->clear(); }
        fields_->setMinimumWidth(preview_enabled_ ? qBound(320, tabs_->sizeHint().width(), 328) : 0);
        preview_->setVisible(preview_enabled_);
        if (opening) { split_->setSizes({565, 485}); }
    }
    layout->addStretch();
    if (auto* previous = scroll_->takeWidget()) {
        previous->hide();
        previous->deleteLater();
    }
    scroll_->setWidget(content.release());
    if (same_node && had_preview != preview_enabled_ && preview_layout_changed_) { preview_layout_changed_(); }
    if (same_node) { scroll_->verticalScrollBar()->setValue(scroll_position); }
    if (auto* table = scroll_->widget()->findChild<QTableView*>("conditionTable"); same_node && table && table->model()->rowCount()) {
        const int count = table->model()->rowCount();
        if (count > condition_count || !select_condition(*table, condition_id, condition_column)) {
            table->setCurrentIndex(table->model()->index(count > condition_count ? count - 1 : std::clamp(condition_row, 0, count - 1), condition_column));
        }
        if (condition_focus) { table->setFocus(Qt::OtherFocusReason); }
    }
    if (!focused_binding.isEmpty()) {
        for (auto* field : scroll_->widget()->findChildren<QWidget*>(QStringLiteral("inlineConstant"))) {
            if (field->property("bindingIsParameter").toBool() == focused_parameter
                && field->property("bindingTarget").toString() == focused_binding) {
                field->setFocus(Qt::OtherFocusReason);
                break;
            }
        }
    }
}

bool EditorInspector::focus_condition(const QString& input)
{
    if (refresh_pending_) { refresh(); }
    auto* table = scroll_->widget() ? scroll_->widget()->findChild<QTableView*>("conditionTable") : nullptr;
    if (!table || !select_condition(*table, input)) { return false; }
    tabs_->setCurrentIndex(0);
    scroll_->ensureWidgetVisible(table);
    table->setFocus(Qt::OtherFocusReason);
    return true;
}

bool EditorInspector::focus_diagnostic_field(const DiagnosticLocation& location)
{
    // Revealing a node queues a rebuild. Focus the new form before returning to the event loop.
    if (refresh_pending_) { refresh(); }
    tabs_->setCurrentIndex(0);
    auto* content = scroll_->widget();
    if (content && location.control_link) {
        for (auto* remove : content->findChildren<QPushButton*>("branchRemoveInvalidLink")) {
            if (remove->property("controlLinkId").toString() == QString::fromStdString(location.control_link->to_string())) {
                scroll_->ensureWidgetVisible(remove);
                remove->setFocus(Qt::OtherFocusReason);
                return true;
            }
        }
    }
    if (!content || (!location.input && !location.parameter)) { return false; }
    if (auto* editor = content->findChild<FormattingEditor*>(); location.node && editor && editor->focus_diagnostic(location)) {
        scroll_->ensureWidgetVisible(editor->focusWidget() ? editor->focusWidget() : editor);
        return true;
    }
    if (location.node && location.input && focus_condition(id_text(*location.input))) { return true; }
    const bool parameter = location.parameter.has_value();
    const auto field = parameter ? id_text(*location.parameter) : id_text(*location.input);
    QWidget* target = nullptr;
    if (location.node && parameter && field == QStringLiteral("conditions")) {
        target = content->findChild<QWidget*>("conditionAdd");
        if (auto* table = content->findChild<QTableView*>("conditionTable"); table && !location.path.empty()) {
            const auto* index = std::get_if<DiagnosticElementIndex>(&location.path.front());
            if (index && index->value < static_cast<std::size_t>(table->model()->rowCount())) {
                const auto row = table->model()->index(static_cast<int>(index->value), 0);
                table->setCurrentIndex(row);
                table->scrollTo(row);
                target = table;
            }
        }
    }
    if (location.node && parameter && field == QStringLiteral("judge_mode")) { target = content->findChild<QWidget*>("conditionMode"); }
    if (location.node && parameter && field == QStringLiteral("mode")) { target = content->findChild<QWidget*>("branchModeValue"); }
    if (location.node && parameter && field == QStringLiteral("routes")) {
        target = content->findChild<QWidget*>("branchAdd");
        if (auto* table = content->findChild<QTreeWidget*>("branchRoutes"); table && !location.path.empty()) {
            if (const auto* row = std::get_if<DiagnosticElementIndex>(&location.path.front());
                row && row->value < static_cast<std::size_t>(table->topLevelItemCount())) {
                table->setCurrentItem(table->topLevelItem(static_cast<int>(row->value)));
                target = table;
            }
        }
    }
    if (location.node) {
        for (const auto& editor : {QStringLiteral("inlineConstant"), QStringLiteral("editBinding"),
                 QStringLiteral("thresholdOutputMask"), QStringLiteral("editRegion")}) {
            for (auto* widget : content->findChildren<QWidget*>(editor)) {
                if (widget->property("bindingIsParameter").toBool() == parameter
                    && widget->property("bindingTarget").toString() == field) {
                    target = widget;
                    break;
                }
            }
            if (target) { break; }
        }
        if (!target && parameter) { target = content->findChild<QWidget*>(QStringLiteral("source_") + field); }
        if (!target && parameter) { target = content->findChild<QWidget*>(QStringLiteral("output_") + field); }
    }
    if (!target && location.input) {
        if (auto* ports = content->findChild<QListWidget*>(QStringLiteral("publicPorts"))) {
            for (int row = 0; row < ports->count(); ++row) {
                if (ports->item(row)->data(Qt::UserRole).toString() == field) {
                    ports->setCurrentRow(row);
                    target = ports;
                    break;
                }
            }
        }
    }
    if (!target) { return false; }
    if (auto* pages = content->findChild<QStackedWidget*>("modulePages")) {
        for (int i = 0; i < pages->count(); ++i) {
            if (pages->widget(i)->isAncestorOf(target)) { tabs_->setCurrentIndex(i); break; }
        }
    }
    for (auto* ancestor = target; ancestor && ancestor != content; ancestor = ancestor->parentWidget()) {
        const auto name = ancestor->property("disclosure").toString();
        if (!name.isEmpty()) { content->findChild<QToolButton*>(name)->setChecked(true); }
    }
    scroll_->ensureWidgetVisible(target);
    target->setFocus(Qt::OtherFocusReason);
    return true;
}

} // namespace visionpro::ui
