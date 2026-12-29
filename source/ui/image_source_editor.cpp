#include "image_source_editor.hpp"
#include "image_source_fields.hpp"
#include "image_source_number.hpp"
#include "camera_form_layout.hpp"
#include "control_scene.hpp"
#include "prototype_icons.hpp"
#include "run_controller.hpp"
#include "workspace_appearance.hpp"
#include "workspace_icons.hpp"

#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/workflow/validation.hpp>

#include <QApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QSettings>
#include <QSignalBlocker>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QWindow>

#include <algorithm>
#include <cmath>
#include <limits>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
using Check = Result<std::monostate>;

class SourceTitle final : public QWidget {
public:
    explicit SourceTitle(QDialog& host) : QWidget(&host)
    {
        setObjectName("sourceTitle");
        setAttribute(Qt::WA_StyledBackground);
        setFixedHeight(36);
        setStyleSheet(R"(
            #sourceTitle { background:#242527; border-top:2px solid #ed501a; }
            #sourceTitle QLabel { color:white; font-size:14px; font-weight:bold; }
            #sourceTitle QToolButton { background:transparent; border:0; color:#dcdddf; font-size:21px; }
            #sourceTitle QToolButton:hover, #sourceTitle QToolButton:focus { background:#54575a; }
            #sourceTitle #sourceClose:hover { background:#d64237; }
        )");
        auto* line = new QHBoxLayout(this);
        line->setContentsMargins(13,0,4,0);
        line->setSpacing(6);
        caption = new QLabel(this);
        caption->setTextFormat(Qt::PlainText);
        caption->setAttribute(Qt::WA_TransparentForMouseEvents);
        line->addWidget(caption);
        auto* help = camera_form::icon_button("sourceHelp", tr("帮助 · 13.1.1 图像源"),
            prototype_icon("CircleHelp", QColor(0xf88016)));
        help->setFixedSize(23,27);
        line->addWidget(help);
        line->addStretch();
        auto* exit = camera_form::icon_button("sourceClose", tr("关闭"), {});
        exit->setText(QStringLiteral("×"));
        exit->setFixedSize(34,32);
        line->addWidget(exit);
        connect(exit, &QToolButton::clicked, &host, &QDialog::close);
        connect(help, &QToolButton::clicked, &host, [&host] {
            // The 4.4.3 Lite PDF starts §13.1.1 on physical PDF page 310.
            // Resolve from the installation (or the source tree in a development build).
            QDir directory(QCoreApplication::applicationDirPath());
            for (int level=0; level<7; ++level) {
                const auto path = directory.filePath(QStringLiteral("docs/Manual/VisionMaster算法开发平台_用户手册_4.4.3Lite_20260515.pdf"));
                if (QFileInfo::exists(path)) {
                    auto url = QUrl::fromLocalFile(path);
                    url.setFragment("page=310");
                    if (QDesktopServices::openUrl(url)) { return; }
                    break;
                }
                if (!directory.cdUp()) { break; }
            }
            auto* guide = new QMessageBox(QMessageBox::Information, tr("13.1.1 图像源"),
                tr("本地图像\n在工作台图像区添加文件或文件夹，可切换图像、限定运行范围或订阅目录。\n\n"
                   "相机\n在相机管理中添加相机，再选择关联相机。曝光与增益由相机可写能力决定。\n\n"
                   "SDK\n执行时使用外部程序提供的本轮图像。\n\n有效参数修改立即生效，使用工作台运行并查看模块结果。"),
                QMessageBox::Ok, &host);
            guide->setAttribute(Qt::WA_DeleteOnClose);
            guide->open();
        });
    }
    QLabel* caption{};
protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && window()->windowHandle()) { window()->windowHandle()->startSystemMove(); }
    }
};

const Binding* binding(const Node& node, const ParameterId& id)
{
    const auto it = std::ranges::find(node.bindings, BindingTarget{id}, &Binding::target);
    return it == node.bindings.end() ? nullptr : &*it;
}

const BindingSource* reference(const Node& node, const ParameterId& id)
{
    const auto* found = binding(node, id);
    return found && found->sources.size() == 1 && !std::holds_alternative<ConfigValue>(found->sources.front())
        ? &found->sources.front() : nullptr;
}

class SourcePicker final : public QDialog {
public:
    using Apply = std::function<bool(std::optional<Binding>)>;
    SourcePicker(QWidget* anchor, SourceChoices choices, const ParameterDescriptor& target, const Binding* current,
        bool attached, Apply apply)
        : QDialog(anchor, (attached ? Qt::Tool : Qt::Popup) | Qt::FramelessWindowHint),
          choices_(std::move(choices)), attached_(attached)
    {
        setObjectName("sourceSubscription");
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(tr("参数订阅"));
        setPalette(configuration_palette());
        setStyleSheet(R"(
            #sourceSubscription { background:#f1f2f4; border:1px solid #53575d; }
            #subscriptionTitle { background:#242527; }
            #subscriptionTitle QLabel { font-weight:bold; color:white; }
            #subscriptionTitle QCheckBox { font-size:12px; color:#ececec; }
            #subscriptionTitle QToolButton { color:#ddd; background:transparent; border:0; font-size:18px; }
            #subscriptionTitle QToolButton:hover, #subscriptionTitle QToolButton:focus { background:#45484b; }
            QTreeWidget { background:white; color:#333941; border:0; outline:0; }
            QTreeWidget::item { height:30px; padding:0 2px; }
            QTreeWidget::item:selected { color:#22262b; background:#ffe1c7; }
            QTreeWidget::item:hover { background:#ededee; }
        )");
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(1,1,1,1);
        root->setSpacing(0);
        auto* bar = new QWidget(this);
        bar->setObjectName("subscriptionTitle");
        bar->setAttribute(Qt::WA_StyledBackground);
        bar->setFixedHeight(attached ? 35 : 27);
        auto* line = new QHBoxLayout(bar);
        line->setContentsMargins(10,0,5,0);
        line->addWidget(new QLabel(tr("参数订阅"), bar));
        line->addStretch();
        if (attached) {
            auto* pref = new QCheckBox(tr("默认方式"), bar);
            pref->setObjectName("sourceSubscriptionDefault");
            pref->setChecked(QSettings().value("imageSource/attached", false).toBool());
            connect(pref, &QCheckBox::toggled, this, [](bool on) { QSettings().setValue("imageSource/attached", on); });
            line->addWidget(pref);
        }
        auto* button = new QToolButton(bar);
        button->setObjectName(attached ? "sourceSubscriptionClose" : "sourceSubscriptionExpand");
        button->setText(attached ? QStringLiteral("×") : QStringLiteral("↗"));
        button->setAccessibleName(attached ? tr("关闭") : tr("弹出参数订阅"));
        button->setToolTip(button->accessibleName());
        button->setFixedSize(24,24);
        line->addWidget(button);
        root->addWidget(bar);
        auto* search = new QLineEdit(this);
        search->hide();
        const auto accept = [target](BindingSourceKind kind, const DataType& type, const ValueSemantics& source) -> Check {
            if ((source.unit != MeasurementUnit::Unspecified && target.semantics.unit != MeasurementUnit::Unspecified
                && source.unit != target.semantics.unit) || (source.coordinate_system && target.semantics.coordinate_system
                && source.coordinate_system != target.semantics.coordinate_system)) {
                return Diagnostic{ErrorCode::CoordinateMismatch, Severity::Error, {}, "单位或坐标系不匹配。"};
            }
            const auto conversion = target.type.kind() == TypeKind::Optional && type.kind() != TypeKind::Optional
                ? ConversionKind::WrapOptional : ConversionKind::Exact;
            return validate_binding(target, kind, type, conversion);
        };
        const auto* old = current && current->sources.size() == 1 ? &current->sources.front() : nullptr;
        const auto policy = current ? current->availability : AvailabilityPolicy{};
        auto* chooser = binding_result_tree(this, choices_, accept, {}, old,
            [this, target, policy](int index, const Selector& path, const DataType* type) {
                selection_.reset();
                if (index < 0 || !type) { return; }
                auto source = choices_.at(index).second.source;
                std::visit([&](auto& ref) { if constexpr (requires { ref.selector; }) { ref.selector = path; } }, source);
                const auto mode = target.type.kind() == TypeKind::Optional && type->kind() != TypeKind::Optional
                    ? ConversionKind::WrapOptional : ConversionKind::Exact;
                selection_ = Binding{target.id, {source}, BindingCardinality::SingleSource, mode, policy};
            }, {}, search);
        chooser->layout()->setContentsMargins(10,8,10,8);
        for (auto* label : chooser->findChildren<QLabel*>()) { label->hide(); }
        auto* tree = chooser->findChild<QTreeWidget*>();
        tree->setHeaderHidden(true);
        tree->setUniformRowHeights(true);
        tree->setIndentation(14);
        tree->setColumnHidden(1, !tree->findChild<QLineEdit*>());
        tree->setColumnWidth(1, 75);
        tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        for (int i=tree->topLevelItemCount()-1; i>=0; --i) {
            auto* group = tree->topLevelItem(i);
            if (group->text(0) == tr("模块结果")) {
                auto children = group->takeChildren();
                delete tree->takeTopLevelItem(i);
                tree->insertTopLevelItems(i,children);
            } else if (group->text(0) == tr("全局与局部变量")) { group->setText(0,tr("变量管理")); }
            else if (group->text(0) == tr("流程或分组输入")) { group->setText(0, tr("流程输入")); }
        }
        auto* none = new QTreeWidgetItem(QStringList{tr("无")});
        none->setSizeHint(0,QSize(0,std::max(30,tree->fontMetrics().height()+6)));
        tree->insertTopLevelItem(0,none);
        if (!old || std::holds_alternative<ConfigValue>(*old)) { tree->collapseAll(); }
        root->addWidget(chooser, 1);
        connect(tree, &QTreeWidget::itemActivated, this, [this, none, apply](QTreeWidgetItem* item) {
            if (item != none && !selection_) { return; }
            const QPointer guard(this);
            if (apply(item == none ? std::nullopt : selection_) && guard) { QDialog::accept(); }
        });
        connect(button, &QToolButton::clicked, this, [this] {
            if (attached_) { reject(); return; }
            close();
            if (expand) { expand(); }
        });
        tree->setFocus(Qt::OtherFocusReason);
    }
    std::function<void()> expand;
    void place(QWidget* anchor)
    {
        anchor_ = anchor;
        anchor->window()->installEventFilter(this);
        reposition();
        show();
        raise();
    }
private:
    bool eventFilter(QObject* receiver, QEvent* event) override
    {
        if (anchor_ && receiver == anchor_->window()) {
            if (event->type() == QEvent::Hide) { reject(); }
            else if (event->type() == QEvent::Move || event->type() == QEvent::Resize) { reposition(); }
        }
        return false;
    }
    void reposition()
    {
        auto* anchor = anchor_.data();
        auto* host = anchor->window();
        const auto area = host->screen()->availableGeometry();
        const auto position = anchor->mapToGlobal(QPoint(0,anchor->height()+2));
        const int w = std::min(238,area.width());
        const int h = std::min(attached_ ? host->height() : 260, area.height());
        int x = attached_ ? host->frameGeometry().right()+5 : position.x();
        int y = attached_ ? host->frameGeometry().top() : position.y();
        if (attached_ && x+w > area.right()) { x = host->frameGeometry().left()-w-4; }
        if (!attached_ && y+h > area.bottom()) { y = position.y()-h-anchor->height()-4; }
        setGeometry(std::clamp(x,area.left(),area.right()+1-w),std::clamp(y,area.top(),area.bottom()+1-h),w,h);
    }
    QPointer<QWidget> anchor_;
    SourceChoices choices_;
    std::optional<Binding> selection_;
    bool attached_;
};

class SourceForm final : public QWidget {
public:
    SourceForm(QWidget* parent, SourceEditorContext context, const ToolDescriptor& tool)
        : QWidget(parent), context_(std::move(context)), tool_(tool)
    {
        setObjectName("imageSourceForm");
        setAttribute(Qt::WA_StyledBackground);
        setPalette(configuration_palette());
        auto bodyFont = font();
        bodyFont.setPixelSize(std::max(13, bodyFont.pixelSize()));
        setFont(bodyFont);
        setStyleSheet(R"(
            #imageSourceForm { background:#f1f2f4; }
            #imageSourceForm QLabel { color:#565e68; }
            #imageSourceForm QLabel:disabled { color:#a6abb4; }
            #imageSourceForm QLabel[sourceHeading="true"] { color:#2d333a; font-size:14px; font-weight:bold; }
            #imageSourceForm QLineEdit, #imageSourceForm QComboBox {
                color:#525b66; background:white; border:1px solid #cbd0d6; border-radius:2px; padding:0 8px;
                selection-background-color:#ffdfc0; selection-color:#292f35;
            }
            #imageSourceForm QLineEdit:focus, #imageSourceForm QComboBox:focus { border-color:#f07a12; }
            #imageSourceForm QLineEdit:disabled, #imageSourceForm QComboBox:disabled { color:#989fa9; background:#eceef0; }
            #imageSourceForm QComboBox { combobox-popup:0; padding-right:1px; }
            #imageSourceForm QComboBox::drop-down { width:15px; border:0; }
            #imageSourceForm QComboBox::down-arrow { width:8px; height:5px; image:url(:/workspace/icons/down.svg); }
            #imageSourceForm QComboBox QAbstractItemView { color:#303640; background:white; selection-background-color:#ffdfc0; selection-color:#303640; }
            #imageSourceForm QCheckBox[commSwitch="true"] { spacing:0; padding:0; }
            #imageSourceForm QCheckBox[commSwitch="true"]::indicator { width:35px; height:19px; image:url(:/workspace/icons/comm-off.svg); }
            #imageSourceForm QCheckBox[commSwitch="true"]::indicator:checked { image:url(:/workspace/icons/comm-on.svg); }
            #imageSourceForm QToolButton, #imageSourceForm QPushButton { background:transparent; border:1px solid transparent; padding:0; }
            #imageSourceForm QToolButton:focus, #imageSourceForm QPushButton:focus,
            #imageSourceForm QPushButton:hover, #imageSourceForm QToolButton:hover { border-color:#e99a50; background:#fff4ea; }
            #imageSourceForm #editBinding { border:1px solid #ccd1d5; border-radius:2px; }
            #imageSourceForm #editBinding:focus, #imageSourceForm #editBinding:hover { border-color:#ed8528; }
            #imageSourceForm QToolButton:disabled { background:transparent; }
        )");
        page_ = new QVBoxLayout(this);
        page_->setContentsMargins(23,12,25,18);
        page_->setSpacing(5);
        page_->setAlignment(Qt::AlignTop);
        const auto* node = current();
        if (!node) { return; }
        const auto source = source_enum(*node,"source_type","Local");
        const bool local = source == "Local";
        const bool folder = local && source_flag(*node,"subscribe_folder");
        group(tr("基本参数"));
        choice("source_type", tr("图像源"), {{"Local", tr("本地图像")}, {"Camera", tr("相机")}, {"SDK", QStringLiteral("SDK")}});
        if (local) {
            choice("decode_mode", tr("像素格式"), {{"Gray8",QStringLiteral("MONO8")}, {"RGB24",QStringLiteral("RGB24")}});
            toggle("embed_images",tr("方案存图"),!folder);
            toggle("show_name",tr("显示图像名称"));
        } else if (source == "Camera") { camera(*node); }

        number("sn_initial", tr("SN 初始值"), local ? "sn_subscription" : nullptr);
        if (local) { number("cache_size", tr("图片缓存")); }
        if (!local || source_enum(*node,"decode_mode","Gray8") == "RGB24") { toggle("output_mono8",tr("输出 Mono8")); }
        if (toggle("stitch",tr("拼接使能"))) {
            number("stitch_start",tr("起始高度"));
            number("stitch_height",tr("拼接高度"));
            if (toggle("clear_on_trigger",tr("触发清空"))) { subscribed("clear_value",tr("触发变量")); }
        }
        group(tr("触发设置"));
        if (local) {
            const bool advance = toggle("auto_next",tr("自动切换"));
            toggle("stop_at_end",tr("最后一张停止"),advance);
        }
        if (toggle("filter_enabled",tr("字符触发过滤"))) {
            subscribed("message",tr("输入字符"));
            textField("trigger_text",tr("触发字符"));
        }
        if (local) {
            group(tr("订阅图片文件夹"));
            if (toggle("subscribe_folder",tr("订阅文件夹"))) {
                textField("folder_path",tr("图像路径"),true);
                toggle("refresh_thumbnails",tr("更新缩略图"));
                toggle("trigger_flow",tr("触发流程执行"));
            }
        }
    }
private:
    const Node* current() const
    {
        const auto* flow = find_workflow(context_.model.draft(), context_.target.workflow);
        const auto* node = flow ? find_node(*flow,context_.target.node) : nullptr;
        return is_image_source(node) ? node : nullptr;
    }
    const ParameterDescriptor& parameter(std::string_view name) const
    {
        return *std::ranges::find(tool_.parameters, name, [](const auto& p){return p.id.text();});
    }
    const ConfigValue& value(std::string_view name) const
    {
        if (const auto* field = source_value(*current(),name)) { return *field; }
        return *parameter(name).default_value;
    }
    template<class Edit> bool edit(Edit change, bool inlineEdit = false)
    {
        if (!isEnabled() || !current()) { return false; }
        // Text edits update the draft immediately without rebuilding the field
        // under the cursor. External edits and undo still refresh the whole form.
        setProperty("sourceInlineEdit",inlineEdit);
        const bool ok = context_.scene.edit_draft(tr("编辑图像源参数"),[&](Solution& draft) -> Check {
            auto flow = std::ranges::find(draft.workflows,context_.target.workflow,&Workflow::id);
            if (flow != draft.workflows.end()) {
                auto n = std::ranges::find(flow->nodes,context_.target.node,&Node::id);
                if (n != flow->nodes.end() && is_image_source(&*n)) { return change(draft,*flow,*n); }
            }
            return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "图像源已移除。"};
        });
        setProperty("sourceInlineEdit",false);
        return ok;
    }
    bool set(const char* name, const ConfigValue& next, bool inlineEdit = false)
    {
        if (!current()) { return false; }
        if (const auto* previous = source_value(*current(),name); previous && *previous == next) { return true; }
        return edit([&](Solution& draft,Workflow&,Node& target) -> Check {
            set_source_value(target,name,next);
            if (std::string_view(name) == "folder_path") { clearDirectorySelection(target); }
            if (std::string_view(name) == "stitch" && *next.as_bool()) { return ensure_source_frame(draft,target,true); }
            if (std::string_view(name) == "source_type") {
                const auto kind = next.as_enum()->text();
                if (kind == "Local" || (kind == "Camera" && source_enum(target,"camera_input","Acquire") == "Acquire")) {
                    auto result = ensure_source_frame(draft,target,false);
                    if (std::holds_alternative<Diagnostic>(result)) { return result; }
                }
                // An empty camera slot is editable. Only a restored association
                // can introduce a conflict when switching back to Camera.
                if (kind == "Camera" && source_enum(target,"camera_input","Acquire") == "Acquire" &&
                    std::ranges::any_of(target.resources,[](const auto& slot) { return slot.slot.text() == "camera"; })) {
                    return validate_camera_edit(context_.model.draft(),draft,context_.model.tool_registry());
                }
            }
            return std::monostate{};
        },inlineEdit);
    }
    static void clearDirectorySelection(Node& node)
    {
        if (source_value(node,"selected_files")) {
            set_source_value(node,"selected_files",std::get<ConfigValue>(ConfigValue::list(DataType::string(),{})));
        }
    }
    void group(const QString& name)
    {
        if (page_->count()) {
            auto* divider = new QFrame(this);
            divider->setFixedHeight(1);
            divider->setStyleSheet("background:#d2d5da;");
            page_->addWidget(divider);
            page_->addSpacing(2);
        }
        auto* heading = new QLabel(name,this);
        heading->setProperty("sourceHeading", true);
        heading->setMinimumHeight(25);
        page_->addWidget(heading);
    }
    QHBoxLayout* row(const char* key, const QString& label, QWidget* field, QWidget* right = nullptr)
    {
        auto* line = new QHBoxLayout;
        line->setSpacing(4);
        auto* name = new QLabel(label,this);
        name->setFixedWidth(std::max(101,name->fontMetrics().horizontalAdvance(tr("显示图像名称"))+4));
        name->setMinimumHeight(30);
        name->setBuddy(field);
        name->setEnabled(field->isEnabled());
        if (field->objectName().isEmpty()) { field->setObjectName(QStringLiteral("source_")+QString::fromLatin1(key)); }
        field->setAccessibleName(label);
        line->addWidget(name);
        if (qobject_cast<QCheckBox*>(field)) {
            line->addWidget(field);
            line->addStretch();
        } else {
            field->setFixedHeight(29);
            field->setMinimumWidth(0);
            field->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
            line->addWidget(field,1);
        }
        if (right) { line->addWidget(right); }
        page_->addLayout(line);
        return line;
    }
    bool toggle(const char* key, const QString& label, bool enabled = true)
    {
        auto* field = camera_form::toggle("");
        const bool before = *value(key).as_bool();
        field->setChecked(before);
        field->setEnabled(enabled);
        connect(field,&QCheckBox::toggled,this,[this,key,field,before](bool on) {
            if (!set(key,ConfigValue::boolean(on))) { QSignalBlocker guard(field); field->setChecked(before); }
        });
        row(key,label,field);
        return before;
    }
    void choice(const char* key, const QString& label, std::initializer_list<std::pair<const char*,QString>> entries)
    {
        auto* field = new QComboBox(this);
        for (const auto& [member,title] : entries) { field->addItem(title,QString::fromLatin1(member)); }
        int index = field->findData(QString::fromUtf8(value(key).as_enum()->text()));
        if (index < 0) { field->setPlaceholderText(tr("原格式（兼容）")); }
        field->setCurrentIndex(index);
        connect(field,&QComboBox::activated,this,[this,field,index,key](int i) {
            const auto next = ConfigValue::enumeration(parameter(key).type,
                source_key<EnumMemberId>(field->itemData(i).toString().toStdString()));
            const auto* selected = std::get_if<ConfigValue>(&next);
            if (!selected || !set(key,*selected)) { field->setCurrentIndex(index); }
        });
        row(key,label,field);
    }

    void select(QWidget* anchor, const char* key, bool attached)
    {
        if (!current() || !isEnabled()) { return; }
        if (picker_) { picker_->close(); }
        const auto& target = parameter(key);
        auto choices = context_.choices(target,reference(*current(),target.id));
        if (target.id.text() == "folder_path" && source_flag(*current(),"trigger_flow")) {
            // A directory trigger arms before any invocation or Group exists.
            const auto& globals = context_.model.draft().variables;
            std::erase_if(choices,[&](const auto& item) {
                const auto* ref = std::get_if<GlobalReference>(&item.second.source);
                return !ref || item.second.type != DataType::string() ||
                    std::ranges::find(globals,ref->variable,&GlobalVariableDefinition::id) == globals.end();
            });
        }
        auto* pick = new SourcePicker(anchor,std::move(choices),target,binding(*current(),target.id),attached,
            [this,key](std::optional<Binding> change) { return applyBinding(key,std::move(change)); });
        picker_ = pick;
        pick->expand = [this,anchor,key]{ select(anchor,key,true); };
        pick->place(anchor);
    }
    bool applyBinding(const char* key, std::optional<Binding> change)
    {
        const auto id = parameter(key).id;
        if (!current()) { return false; }
        const auto* existing = reference(*current(),id);
        if (!change && !existing) { context_.refresh(); return true; }
        if (change && existing && *existing == change->sources.front()) { return true; }
        if (!change) {
            const QPointer guard(this);
            if (QMessageBox::question(this,tr("取消订阅"),tr("确定解除当前参数的订阅？")) != QMessageBox::Yes || !guard) { return false; }
        }
        const auto remembered = std::pair{context_.target.node,id};
        if (change) {
            if (const auto* prior = source_value(*current(),key)) { context_.constants.insert_or_assign(remembered,*prior); }
        }
        return edit([&](Solution& draft,Workflow& flow,Node& node) -> Check {
            if (id.text() == "folder_path") { clearDirectorySelection(node); }
            std::erase_if(node.bindings,[&](const auto& item) { return item.target == BindingTarget{id}; });
            if (change) {
                node.bindings.push_back(*change);
                return validate_edited_binding(draft,flow,node,id,context_.model.tool_registry().descriptors());
            }
            const auto prior = context_.constants.find(remembered);
            if (prior != context_.constants.end()) { set_source_value(node,key,prior->second); }
            return std::monostate{};
        });
    }
    QPushButton* mode(const char* key)
    {
        auto* action = new QPushButton(prototype_icon("Link",QColor(0xba815a)),QString{},this);
        action->setObjectName("editBinding");
        action->setProperty("bindingTarget",QString::fromLatin1(key));
        action->setProperty("bindingIsParameter",true);
        action->setAccessibleName(tr("切换为参数订阅"));
        action->setToolTip(action->accessibleName());
        action->setAutoDefault(false);
        action->setIconSize({19,19});
        action->setFixedSize(25,25);
        return action;
    }
    QLineEdit* subscriptionField(const char* key, const QString& label)
    {
        auto* text = new QLineEdit(this);
        text->setReadOnly(true);
        text->setPlaceholderText(tr("请选择"));
        text->setObjectName(QStringLiteral("source_")+QString::fromLatin1(key));
        text->setAccessibleName(label);
        text->setFixedHeight(29);
        text->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Fixed);
        if (const auto* ref = reference(*current(),parameter(key).id)) {
            text->setText(context_.describe(*ref));
            text->setToolTip(text->text());
            text->setCursorPosition(0);
        }
        auto* pick = text->addAction(prototype_icon("Link",QColor(0xba815a)),QLineEdit::TrailingPosition);
        pick->setObjectName("sourceChooseReference");
        pick->setText(tr("订阅%1").arg(label));
        pick->setToolTip(pick->text());
        const auto open = [this,key,text] { select(text,key,QSettings().value("imageSource/attached",false).toBool()); };
        connect(pick,&QAction::triggered,this,open);
        connect(text,&QLineEdit::returnPressed,this,open);
        return text;
    }
    void subscribed(const char* key, const QString& label, bool enabled = true)
    {
        auto* text = subscriptionField(key,label);
        text->setEnabled(enabled);
        row(key,label,text);
    }
    void number(const char* key, const QString& label, const char* subscription = nullptr,
        std::optional<SourceNumberRange> capability = {})
    {
        const bool integer = parameter(key).type == DataType::integer();
        if (subscription && reference(*current(),parameter(subscription).id)) {
            subscribed(subscription,label,integer || capability.has_value());
            return;
        }
        auto limits = capability.value_or(SourceNumberRange{});
        const auto& p = parameter(key);
        if (p.constraints.integer_range) {
            limits.maximum = static_cast<double>(p.constraints.integer_range->maximum);
            if (p.id.text() == "cache_size") { limits.unit = tr("张"); }
            else if (p.id.text().starts_with("stitch_")) { limits.unit = "px"; }
        }
        auto* field = source_number(this,context_.scene.undoStack(),value(key),limits,
            [this,key](const ConfigValue& next) { return set(key,next,true); });
        auto* link = subscription ? mode(subscription) : nullptr;
        field->setEnabled(integer || capability.has_value());
        auto* line = row(key,label,field,link);
        if (!link) { return; }
        link->setEnabled(field->isEnabled());
        connect(link,&QPushButton::clicked,this,[this,field,link,line,subscription,label] {
            // The draft stays on the last valid constant until a reference is chosen.
            auto* pending = subscriptionField(subscription,label);
            field->hide();
            link->hide();
            line->addWidget(pending,1);
            pending->show();
            pending->setFocus();
        });
    }
    void textField(const char* key, const QString& label, bool folder = false)
    {
        if (folder && reference(*current(),parameter(key).id)) { subscribed(key,label); return; }
        auto* field = new QLineEdit(QString::fromStdString(*value(key).as_string()),this);
        QToolButton* browse = nullptr;
        if (folder) {
            auto* subscribe = field->addAction(prototype_icon("Link",QColor(0xba815a)),QLineEdit::TrailingPosition);
            subscribe->setObjectName("sourceChooseReference");
            subscribe->setToolTip(tr("订阅图像路径"));
            connect(subscribe,&QAction::triggered,this,[this,key,field] { select(field,key,QSettings().value("imageSource/attached",false).toBool()); });
            browse = camera_form::icon_button("sourceBrowseFolder",tr("选择目录"),prototype_icon("FolderInput",QColor(0x737a84)));
            browse->setFixedSize(25,25);
            connect(browse,&QToolButton::clicked,this,[this,key,field] {
                const auto initial = value(key).as_string()->empty() ? QSettings().value("imageSource/lastDirectory").toString()
                    : QString::fromStdString(*value(key).as_string());
                auto* dialog = new QFileDialog(this,tr("选择图像目录"),initial);
                dialog->setObjectName("sourceFolderPicker");
                dialog->setFileMode(QFileDialog::Directory);
                dialog->setOption(QFileDialog::ShowDirsOnly);
                dialog->setAttribute(Qt::WA_DeleteOnClose);
                connect(dialog,&QFileDialog::fileSelected,this,[this,key,field](const QString& path) {
                    if (path.isEmpty() || !QDir::isAbsolutePath(path)) { return; }
                    const auto next = ConfigValue::string(QDir::fromNativeSeparators(path).toStdString());
                    if (const auto* v = std::get_if<ConfigValue>(&next); v && set(key,*v,true)) {
                        field->setText(path);
                        QSettings().setValue("imageSource/lastDirectory",path);
                    }
                });
                dialog->open();
            });
        }
        connect(field,&QLineEdit::textEdited,this,[this,field,key,folder](const QString& text) {
            const auto next = ConfigValue::string(text.toStdString());
            const auto* v = std::get_if<ConfigValue>(&next);
            const bool legal = v && (!folder || text.isEmpty() || QDir::isAbsolutePath(text)) && set(key,*v,true);
            field->setStyleSheet(legal ? QString{} : QStringLiteral("QLineEdit { border:1px solid #c1342c; }"));
            if (folder) { field->setToolTip(legal ? text : tr("请输入绝对目录或 UNC 共享路径")); }
        });
        connect(field,&QLineEdit::editingFinished,this,[this,field,key] {
            if (!current() || !field->isVisible() || reference(*current(),parameter(key).id)) { return; }
            field->setText(QString::fromStdString(*value(key).as_string()));
            field->setStyleSheet({});
        });
        row(key,label,field,browse);
    }
    void camera(const Node& node)
    {
        const auto& solution = context_.model.draft();
        const auto slot = source_key<SchemaId>("camera");
        const auto prior = std::ranges::find(node.resources,slot,&NodeResourceBinding::slot);
        auto id = prior == node.resources.end() ? std::nullopt : std::optional{prior->resource.id};
        const bool delivered = source_enum(node,"camera_input","Acquire") == "Delivered";
        const auto* flow = find_workflow(solution,context_.target.workflow);
        if (delivered) {
            id.reset();
            const auto input = std::ranges::find(node.bindings,BindingTarget{source_key<InputId>("image")},&Binding::target);
            if (flow && flow->trigger && flow->trigger->camera && input != node.bindings.end() && input->sources.size() == 1) {
                const auto* ref = std::get_if<ScopedInputReference>(&input->sources.front());
                if (ref && ref->workflow == flow->id && !ref->group && ref->input == flow->trigger->camera->image_input) {
                    id = flow->trigger->camera->device;
                }
            }
        }
        const auto it = id ? std::ranges::find(solution.resources,*id,&ResourceDefinition::id) : solution.resources.end();
        const auto* resource = it != solution.resources.end() && is_camera_resource(*it) ? &*it : nullptr;
        if (delivered) {
            auto* origin = new QLabel(resource ? tr("%1（流程触发相机）").arg(QString::fromStdString(camera_display_name(solution,*resource)))
                : id ? tr("相机不可用") : tr("由本轮图像输入提供"),this);
            origin->setTextFormat(Qt::PlainText);
            origin->setToolTip(origin->text());
            origin->setObjectName("sourceDeliveredCamera");
            row("camera",tr("关联相机"),origin);
        } else {
            auto* cameras = new QComboBox(this);
            cameras->setObjectName("selectNodeResource");
            cameras->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            cameras->addItem(tr("未关联"));
            for (const auto& r : solution.resources) {
                if (!is_camera_resource(r)) { continue; }
                cameras->addItem(QString::fromStdString(camera_display_name(solution,r)),QString::fromStdString(r.id.to_string()));
                cameras->setItemData(cameras->count()-1,cameras->itemText(cameras->count()-1),Qt::ToolTipRole);
            }
            if (id) {
                const auto name = QString::fromStdString(id->to_string());
                if (!resource) { cameras->addItem(tr("相机不可用 [%1]").arg(name.left(8)),name); }
                cameras->setCurrentIndex(cameras->findData(name));
            }
            cameras->setToolTip(cameras->currentText());
            connect(cameras,&QComboBox::activated,this,[this,slot,cameras,previous=cameras->currentIndex()](int index) {
                if (index == previous) { return; }
                const auto identifier = cameras->itemData(index).toString();
                if (!edit([&](Solution& draft,Workflow&,Node& target) -> Check {
                    std::erase_if(target.resources,[&](const auto& x){return x.slot == slot;});
                    if (identifier.isEmpty()) { return std::monostate{}; }
                    const auto found = std::ranges::find_if(draft.resources,[&](const auto& r) {
                        return is_camera_resource(r) && QString::fromStdString(r.id.to_string()) == identifier;
                    });
                    if (found == draft.resources.end()) { return Diagnostic{ErrorCode::UnknownTarget,Severity::Error,{},"关联相机已移除。"}; }
                    target.resources.push_back({slot,{found->id,ResourceKind::Device,{}}});
                    return validate_camera_edit(context_.model.draft(),draft,context_.model.tool_registry());
                })) { cameras->setCurrentIndex(previous); }
            });
            auto* manager = camera_form::icon_button("openSourceCameraManager",tr("相机管理"),
                workspace_icon(WorkspaceIcon::Camera,configuration_colors().secondary));
            manager->setFixedSize(25,25);
            manager->setEnabled(bool(context_.manage));
            connect(manager,&QToolButton::clicked,this,[this,slot] {
                // Undo or another editor can replace the slot before this
                // form's pending refresh. Capture the binding at click time.
                const auto* source = current();
                if (!context_.manage || !source || source_enum(*source,"source_type","Local") != "Camera" ||
                    source_enum(*source,"camera_input","Acquire") != "Acquire") return;
                const auto binding = std::ranges::find(source->resources,slot,&NodeResourceBinding::slot);
                const auto original = binding == source->resources.end() ? std::nullopt : std::optional{binding->resource.id};
                context_.manage({context_.target.workflow,context_.target.node,slot,original});
            });
            row("camera",tr("关联相机"),cameras,manager);
        }
        const auto controls = [this,delivered,id]() {
            std::pair<std::optional<CameraFeature>,std::optional<CameraFeature>> fields;
            if (!id || delivered || !context_.runs || !current()) { return fields; }
            const auto devices = context_.runs->existing_device_manager();
            if (!devices || context_.runs->is_camera_receiver_for(*id)) { return fields; }
            const auto& resources = context_.model.draft().resources;
            const auto item = std::ranges::find(resources,*id,&ResourceDefinition::id);
            if (item == resources.end()) { return fields; }
            const auto acquisition = camera_acquisition_settings(*item);
            const auto* settings = std::get_if<std::optional<CameraAcquisitionSettings>>(&acquisition);
            if (!settings || (*settings ? (*settings)->mode == CameraMode::Hardware : source_enum(*current(),"mode","Single") == "Hardware")) { return fields; }
            const auto caps = devices->camera_capabilities(*item);
            if (!caps || caps->role == CameraAccessRole::MulticastMonitor || caps->trigger_mode == CameraMode::Hardware) { return fields; }
            for (auto field : caps->features) {
                if (!field.writable || !field.readable || !field.minimum || !field.maximum ||
                    !std::isfinite(*field.minimum) || !std::isfinite(*field.maximum) || *field.minimum > *field.maximum ||
                    !std::isfinite(field.increment) || field.increment < 0) { continue; }
                // The instantaneous readback must not reset a value being typed.
                field.current = false;
                if (field.key == "ExposureTime" && *field.maximum > 0) { fields.first = field; }
                if (field.key == "Gain") { fields.second = field; }
            }
            return fields;
        };
        const auto capabilities = controls();
        if (resource && !delivered && context_.runs) {
            auto* poll = new QTimer(this);
            connect(poll,&QTimer::timeout,this,[this,controls,capabilities] {
                if (isVisible() && controls() != capabilities) { context_.refresh(); }
            });
            poll->start(600);
        }
        const auto control = [&](const char* flag, const QString& name, const char* key, const QString& label, const auto& feature) {
            if (!toggle(flag,name,feature.has_value() || source_flag(node,flag))) { return; }
            std::optional<SourceNumberRange> range;
            if (feature) {
                double low = *feature->minimum;
                if (feature->key == "ExposureTime" && low <= 0) {
                    low = feature->increment > 0 ? low + (std::floor(-low / feature->increment) + 1) * feature->increment
                        : std::numeric_limits<double>::min();
                }
                if (low <= *feature->maximum) {
                    range = SourceNumberRange{low,*feature->maximum,feature->increment,QString::fromStdString(feature->unit)};
                }
            }
            number(key,label,key,range);
        };
        control("control_exposure",tr("控制曝光"),"exposure_us",tr("曝光"),capabilities.first);
        control("control_gain",tr("控制增益"),"gain",tr("增益"),capabilities.second);
    }
    SourceEditorContext context_;
    const ToolDescriptor& tool_;
    QVBoxLayout* page_{};
    QPointer<SourcePicker> picker_;
};
} // namespace

QWidget* image_source_editor(QWidget* parent, SourceEditorContext context, const ToolDescriptor& tool)
{
    return new SourceForm(parent,std::move(context),tool);
}

void configure_source_window(QDialog& dialog, bool enabled, const QString& title)
{
    auto* layout = static_cast<QVBoxLayout*>(dialog.layout());
    auto* strip = dialog.findChild<QWidget*>("sourceTitle",Qt::FindDirectChildrenOnly);
    if (enabled && !strip) { strip = new SourceTitle(dialog); }
    if (enabled && layout->indexOf(strip) != 0) {
        layout->removeWidget(strip);
        layout->insertWidget(0,strip);
    }
    if (enabled) {
        auto* caption = static_cast<SourceTitle*>(strip)->caption;
        caption->setText(caption->fontMetrics().elidedText(title,Qt::ElideRight,282));
        caption->setToolTip(title);
        dialog.setWindowTitle(title);
    }
    if (dialog.property("sourceLayout").toBool() == enabled) { return; }
    dialog.setProperty("sourceLayout",enabled);
    if (enabled) {
        dialog.setProperty("standardGeometry",dialog.saveGeometry());
        dialog.setProperty("standardSize",dialog.size());
        dialog.setProperty("standardSpacing",layout->spacing());
        dialog.setProperty("standardMargins",QVariant::fromValue(layout->contentsMargins()));
    }
    dialog.setWindowFlag(Qt::FramelessWindowHint,enabled);
    strip->setVisible(enabled);
    dialog.setSizeGripEnabled(!enabled);
    dialog.findChild<QDialogButtonBox*>(QString{},Qt::FindDirectChildrenOnly)->setVisible(!enabled);
    if (enabled) {
        layout->setContentsMargins(1,1,1,1);
        layout->setSpacing(0);
        dialog.setStyleSheet("QDialog#propertiesDialog { background:#474b50; }");
        resize_source_window(dialog);
        const auto area = dialog.screen()->availableGeometry();
        dialog.move(area.center()-QPoint(dialog.width()/2,dialog.height()/2));
    } else {
        dialog.setMinimumSize(0,0);
        dialog.setMaximumSize(QWIDGETSIZE_MAX,QWIDGETSIZE_MAX);
        dialog.setStyleSheet({});
        layout->setContentsMargins(dialog.property("standardMargins").value<QMargins>());
        layout->setSpacing(dialog.property("standardSpacing").toInt());
        dialog.restoreGeometry(dialog.property("standardGeometry").toByteArray());
    }
}

void resize_source_window(QDialog& dialog)
{
    if (!dialog.property("sourceLayout").toBool()) { return; }
    const auto* form = dialog.findChild<QWidget*>("imageSourceForm");
    if (!form) { return; }
    const auto area = dialog.screen()->availableGeometry();
    const auto height = std::min(form->sizeHint().height()+38,std::max(160,area.height()-48));
    dialog.setFixedSize(std::min(400,area.width()),height);
    if (dialog.isVisible() && dialog.frameGeometry().bottom() > area.bottom()) {
        dialog.move(dialog.x(),std::max(area.top(),area.bottom()-height+1));
    }
}
} // namespace visionpro::ui
