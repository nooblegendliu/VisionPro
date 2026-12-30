#include "camera_management_forms.hpp"
#include "camera_card_forms.hpp"
#include "camera_form_layout.hpp"

#include "camera_feature_widgets.hpp"
#include "communication_workspace.hpp"
#include "prototype_icons.hpp"
#include "workspace_style.hpp"
#include <QButtonGroup>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QMenu>
#include <QMouseEvent>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QRadioButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStyle>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <limits>
#include <map>
#include <tuple>

namespace visionpro::ui {
using namespace infrastructure;
namespace {
using namespace camera_form;

using Groups = std::vector<CameraFavoriteGroup>;
using TreeSchema = std::vector<std::tuple<std::string, std::string, std::string>>;

QString label_for(const CameraCapabilities& caps, const std::string& key)
{
    const auto it = std::ranges::find(caps.features, key, &CameraFeature::key);
    if (it == caps.features.end()) return QString::fromStdString(key) + QObject::tr("（不可用）");
    return QString::fromStdString(it->label.empty() ? key : it->label);
}

QVBoxLayout* secondary(QDialog& dialog, const QString& title)
{
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    add_communication_title(dialog, *layout, title);
    const auto available = dialog.screen()->availableGeometry().size();
    dialog.resize(qMin(550, available.width() - 24), qMin(530, available.height() - 24));
    return layout;
}

QDialogButtonBox* buttons_for(QDialog& dialog, QVBoxLayout& layout, bool cancel = true)
{
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("确定"));
    if (cancel) {
        buttons->addButton(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    }
    add_communication_footer(layout, buttons);
    return buttons;
}

class FavoritesDialog final : public QDialog {
public:
    FavoritesDialog(QWidget* parent, Groups groups, const CameraCapabilities& capabilities)
        : QDialog(parent), groups_(std::move(groups)), caps_(capabilities)
    {
        setObjectName("cameraFavoritesDialog");
        auto* layout = secondary(*this, tr("自定义编辑"));
        auto* toolbar = new QHBoxLayout;
        toolbar->setContentsMargins(16,14,16,12);
        toolbar->setSpacing(8);
        auto* add = new QPushButton(tr("添加分组"));
        add->setIcon(prototype_icon("Plus", QColor("#45484c")));
        add->setObjectName("cameraAddGroup");
        add->setAutoDefault(false);
        toolbar->addWidget(add);
        toolbar->addStretch(1);
        toolbar->addWidget(new QLabel(tr("勾选参数移动至")));
        target_ = new QComboBox;
        target_->setObjectName("cameraMoveGroup");
        target_->setPlaceholderText(tr("选择目标分组"));
        target_->setMinimumWidth(136);
        target_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        toolbar->addWidget(target_, 1);
        layout->addLayout(toolbar);
        scroll_ = new QScrollArea;
        scroll_->setWidgetResizable(true);
        scroll_->setFrameShape(QFrame::NoFrame);
        layout->addWidget(scroll_, 1);
        connect(add, &QPushButton::clicked, this, [this] { add_group(); });
        connect(target_, &QComboBox::activated, this, [this](int index) {
            if (index < 0) return;
            const auto destination = target_->itemData(index).toUInt();
            if (destination == source_ || destination >= groups_.size()) return;
            auto& from = groups_[source_].features;
            auto& to = groups_[destination].features;
            to.insert(to.end(), from.begin(), from.end());
            from.clear();
            rebuild();
        });
        connect(buttons_for(*this, *layout), &QDialogButtonBox::accepted, this, &QDialog::accept);
        rebuild();
    }

    Groups take_groups() { return std::move(groups_); }
private:
    void add_group()
    {
        const QPointer<QDialog> guard = new QDialog(this);
        auto& dialog = *guard;
        dialog.setObjectName("cameraGroupNameDialog");
        auto* layout = secondary(dialog, tr("添加分组"));
        auto* field = new QHBoxLayout;
        field->setContentsMargins(20,18,20,18);
        field->addWidget(new QLabel(tr("分组名称")));
        auto* input = new QLineEdit;
        input->setObjectName("cameraGroupName");
        field->addWidget(input, 1);
        layout->addLayout(field);
        auto* error = new QLabel;
        error->setContentsMargins(20,0,20,10);
        error->setProperty("commError", true);
        layout->addWidget(error);
        const auto validate = [&] {
            const auto name = input->text().trimmed();
            if (name.isEmpty()) error->setText(tr("分组名称不能为空。"));
            else if (std::ranges::find(groups_, name.toStdString(), &CameraFavoriteGroup::name) != groups_.end())
                error->setText(tr("分组名称已被使用。"));
            else return true;
            input->setFocus();
            return false;
        };
        connect(buttons_for(dialog, *layout), &QDialogButtonBox::accepted, &dialog, [&] {
            if (validate()) dialog.accept();
        });
        dialog.resize(370, dialog.sizeHint().height());
        input->setFocus();
        const auto accepted = dialog.exec() == QDialog::Accepted;
        if (!guard) return;
        if (accepted && validate()) groups_.push_back({input->text().trimmed().toStdString(), {}});
        else { delete guard.data(); return; }
        delete guard.data();
        source_ = groups_.size() - 1;
        rebuild();
    }

    void update_targets()
    {
        target_->clear();
        for (std::size_t i = 0; i < groups_.size(); ++i) {
            if (i == source_) continue;
            target_->addItem(QString::fromStdString(groups_[i].name), static_cast<unsigned>(i));
        }
        target_->setCurrentIndex(-1);
        target_->setEnabled(target_->count() && !groups_[source_].features.empty());
    }

    QToolButton* remove_button(const QString& name, const QString& hint)
    {
        auto* remove = icon_button("", hint, prototype_icon("CircleX", QColor("#7e8993")));
        remove->setObjectName(name);
        remove->setFixedSize(25,25);
        return remove;
    }

    void rebuild()
    {
        if (auto* old = scroll_->takeWidget()) {
            old->hide();
            old->deleteLater();
        }
        auto* content = new QWidget;
        auto* rows = new QVBoxLayout(content);
        rows->setContentsMargins(16,4,16,12);
        rows->setSpacing(7);
        auto* radios = new QButtonGroup(content);
        QRadioButton* active = nullptr;
        for (std::size_t i = 0; i < groups_.size(); ++i) {
            const auto& group = groups_[i];
            const auto name = QString::fromStdString(group.name);
            auto* header = new QWidget;
            header->setStyleSheet("background:#e6e8ea");
            auto* line = new QHBoxLayout(header);
            line->setContentsMargins(8,4,5,4);
            auto* radio = new QRadioButton(QString(name).replace("&", "&&"));
            radio->setObjectName(QStringLiteral("cameraGroup_%1").arg(i));
            radio->setToolTip(name);
            radio->setAccessibleName(name);
            radio->setMinimumHeight(25);
            radios->addButton(radio);
            if (i == source_) { radio->setChecked(true); active = radio; }
            connect(radio, &QRadioButton::clicked, this, [this, i] {
                source_ = i;
                update_targets();
            });
            line->addWidget(radio, 1);
            if (i) {
                auto* remove = remove_button(QStringLiteral("cameraRemoveGroup_%1").arg(i), tr("删除分组和组内收藏"));
                line->addWidget(remove);
                connect(remove, &QToolButton::clicked, this, [this, i] {
                    groups_.erase(groups_.begin() + i);
                    if (source_ == i) source_ = 0;
                    else if (source_ > i) --source_;
                    rebuild();
                });
            }
            rows->addWidget(header);
            for (const auto& key : group.features) {
                auto* entry = new QHBoxLayout;
                entry->setContentsMargins(30,0,5,0);
                auto* label = new QLabel(label_for(caps_, key));
                label->setTextFormat(Qt::PlainText);
                label->setToolTip(QString::fromStdString(key));
                entry->addWidget(label, 1);
                auto* remove = remove_button("cameraRemoveFavorite_" + QString::fromStdString(key), tr("取消收藏"));
                entry->addWidget(remove);
                connect(remove, &QToolButton::clicked, this, [this, i, key] {
                    std::erase(groups_[i].features, key);
                    rebuild();
                });
                rows->addLayout(entry);
            }
        }
        rows->addStretch();
        scroll_->setWidget(content);
        if (active) scroll_->ensureWidgetVisible(active);
        update_targets();
    }

    Groups groups_;
    CameraCapabilities caps_;
    std::size_t source_{};
    QScrollArea* scroll_;
    QComboBox* target_;
};

} // namespace

void CameraManagementForms::prepare_context_view(QAbstractItemView& view)
{
    // QAbstractItemView normally selects the item on press, before sending
    // the context event. In the camera list this also starts a different poll.
    class PreserveSelection final : public QObject {
    public:
        using QObject::QObject;
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseButtonRelease &&
                event->type() != QEvent::MouseButtonDblClick) return false;
            return static_cast<QMouseEvent*>(event)->button() == Qt::RightButton;
        }
    };
    view.setContextMenuPolicy(Qt::CustomContextMenu);
    view.viewport()->installEventFilter(new PreserveSelection(view.viewport()));
}

struct CameraManagementForms::Features {
    explicit Features(CameraManagementForms& parent) : owner(parent) {}

    CameraManagementForms& owner;
    Form common;
    std::vector<CameraFeatureEditor*> fields, favorites, properties;
    QVBoxLayout* groups_layout{};
    QWidget *gain_lower{}, *gain_upper{}, *line_heading{}, *line_rate{}, *actual_line{};
    QPushButton *open{}, *custom_open{}, *edit{};
    CameraCapabilities capabilities;
    Groups groups;
    std::vector<QString> captions;
    std::optional<core::ResourceId> selected;
    bool editable{}, pending{};
    QTreeWidget* tree{};
    QLabel* tree_error{};
    TreeSchema schema;
    QDialog* active{};

    CameraFeatureEditor* editor(const std::string& key, const std::string& object)
    {
        auto* control = new CameraFeatureEditor(key, object.c_str());
        control->write_feature = [this](CameraFeatureSetting value) {
            if (tree_error) tree_error->hide();
            if (owner.write_feature) owner.write_feature(std::move(value));
        };
        control->validation_error = [this](const QString& message) {
            if (tree_error) {
                tree_error->setText(message);
                tree_error->show();
            } else if (owner.validation_error) owner.validation_error(message);
        };
        return control;
    }

    QWidget* field(const QString& label, const std::string& key, const char* name)
    {
        fields.push_back(editor(key, name));
        return common.row(label, fields.back());
    }

    void discard()
    {
        for (auto* entries : {&fields, &favorites, &properties})
            for (auto* entry : *entries) entry->discard_edit();
    }

    void update_groups(Groups next)
    {
        if (next.empty()) next.push_back({"默认分组", {}});
        std::vector<QString> names;
        for (const auto& group : next)
            for (const auto& key : group.features) names.push_back(label_for(capabilities, key));
        if (next == groups && names == captions) return;
        groups = std::move(next);
        captions = std::move(names);
        for (auto* control : favorites) control->discard_edit();
        favorites.clear();
        while (auto* item = groups_layout->takeAt(0)) {
            delete item->widget();
            delete item;
        }
        for (const auto& group : groups) {
            auto* title = new QLabel(QString::fromStdString(group.name));
            title->setTextFormat(Qt::PlainText);
            title->setProperty("commHeading", true);
            title->setContentsMargins(0,12,0,3);
            title->setWordWrap(true);
            groups_layout->addWidget(title);
            for (const auto& key : group.features) {
                auto* control = editor(key, "cameraFavorite_" + key);
                common.row(captions[favorites.size()], control, nullptr, groups_layout);
                favorites.push_back(control);
            }
        }
    }

    void update_tree()
    {
        if (!tree) return;
        TreeSchema next;
        for (const auto& f : capabilities.features) next.emplace_back(f.category, f.key, f.label);
        if (schema == next) return;
        schema = std::move(next);
        for (auto* control : properties) control->discard_edit();
        properties.clear();
        tree->clear();
        std::map<std::string, QTreeWidgetItem*> categories;
        for (const auto& [section, key, label] : schema) {
            auto*& group = categories[section];
            if (!group) {
                const auto title = section.empty() ? tr("相机参数") : QString::fromStdString(section);
                group = new QTreeWidgetItem(tree, {title});
                group->setFirstColumnSpanned(true);
                group->setExpanded(true);
                auto font = group->font(0);
                font.setBold(true);
                group->setFont(0, font);
            }
            auto* item = new QTreeWidgetItem(group, {QString::fromStdString(label.empty() ? key : label)});
            item->setData(0, Qt::UserRole, QString::fromStdString(key));
            item->setToolTip(0, QString::fromStdString(key));
            item->setSizeHint(0, QSize(0, 36));
            auto* control = editor(key, "cameraProperty_" + key);
            tree->setItemWidget(item, 1, control);
            properties.push_back(control);
        }
        tree->expandAll();
    }

    void refresh()
    {
        update_tree();
        for (auto* entries : {&fields, &favorites, &properties})
            for (auto* entry : *entries) entry->display(&capabilities, editable, pending);
    }

    void show_properties()
    {
        const auto camera = selected;
        const QPointer<QDialog> guard = new QDialog(&owner);
        auto& dialog = *guard;
        dialog.setObjectName("cameraPropertiesDialog");
        auto* layout = secondary(dialog, tr("相机参数"));
        tree = new QTreeWidget;
        tree->setObjectName("cameraFeatureTree");
        tree->setHeaderLabels({tr("属性"), tr("当前值")});
        tree->setIndentation(15);
        tree->setColumnWidth(0, 246);
        tree->setFrameShape(QFrame::NoFrame);
        prepare_context_view(*tree);
        tree->setSelectionMode(QAbstractItemView::SingleSelection);
        tree->setStyleSheet("QTreeWidget::item { min-height:30px; }");
        layout->addWidget(tree, 1);
        tree_error = new QLabel;
        tree_error->setObjectName("cameraPropertiesError");
        tree_error->setProperty("commError", true);
        tree_error->setTextFormat(Qt::PlainText);
        tree_error->setWordWrap(true);
        tree_error->setContentsMargins(12,6,12,6);
        tree_error->hide();
        layout->addWidget(tree_error);
        auto* buttons = buttons_for(dialog, *layout, false);
        buttons->button(QDialogButtonBox::Ok)->setAutoDefault(false);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        const auto original = groups;
        auto staged = original;
        connect(tree, &QTreeWidget::customContextMenuRequested, &dialog, [&](QPoint at) {
            const QPersistentModelIndex index(tree->indexAt(at).siblingAtColumn(0));
            const QPersistentModelIndex selection(tree->currentIndex());
            const auto key = index.data(Qt::UserRole).toString().toStdString();
            if (key.empty() || !owner.favorite_revision) return;
            const auto revision = owner.favorite_revision();
            const auto allowed = [&] {
                return guard && dialog.isVisible() && camera == selected && editable && !pending &&
                    revision && revision == owner.favorite_revision() && index.isValid() && selection == tree->currentIndex() &&
                    index.data(Qt::UserRole).toString().toStdString() == key && original == groups && !staged.empty() &&
                    std::ranges::none_of(staged, [&](const auto& group) {
                        return std::ranges::find(group.features, key) != group.features.end();
                    });
            };
            const QPointer<QMenu> menu = new QMenu(&dialog);
            menu->setObjectName("cameraFeatureMenu");
            style_context_menu(*menu);
            auto* add = menu->addAction(tr("添加至收藏夹"));
            add->setObjectName("addCameraFavoriteHere");
            add->setEnabled(allowed());
            if (menu->exec(tree->viewport()->mapToGlobal(at)) == add && menu && allowed())
                staged.front().features.push_back(key);
            delete menu.data();
        });
        active = &dialog;
        refresh();
        dialog.exec();
        if (!guard) return;
        active = nullptr;
        tree = nullptr;
        tree_error = nullptr;
        properties.clear();
        schema.clear();
        delete guard.data();
        if (owner.isVisible() && owner.isEnabled() && camera == selected && original == groups && staged != original && owner.edit_favorites)
            owner.edit_favorites(std::move(staged));
    }

    void edit_groups()
    {
        const auto camera = selected;
        const QPointer<FavoritesDialog> dialog = new FavoritesDialog(&owner, groups, capabilities);
        active = dialog.data();
        const auto accepted = dialog->exec() == QDialog::Accepted;
        if (!dialog) return;
        active = nullptr;
        auto edited = dialog->take_groups();
        delete dialog.data();
        if (!accepted || !owner.isVisible() || camera != selected) return;
        if (edited != groups && owner.edit_favorites) owner.edit_favorites(std::move(edited));
    }
};

CameraManagementForms::CameraManagementForms(QWidget* parent)
    : QStackedWidget(parent), features_(std::make_unique<Features>(*this))
{
    setObjectName("cameraPages");
    addWidget(blank_ = new QWidget);
    tabs = new QTabWidget;
    tabs->setObjectName("cameraManagementTabs");
    tabs->setDocumentMode(true);
    addWidget(tabs);
    auto& controls = *features_;
    auto& common = controls.common;
    tabs->addTab(common.scroll, tr("常用参数"));
    common.group(tr("相机连接"));
    common.row(tr("GenTL相机"), gentl = toggle("cameraGenTL"));
    method = choices({tr("枚举"), tr("跨网段 IP")});
    method->setObjectName("cameraConnectionMethod");
    methodRow_ = common.row(tr("类型选择"), method);
    cti = reading("cameraCtiFile");
    browse = icon_button("cameraBrowseCti", tr("选择 Cti 文件"), style()->standardIcon(QStyle::SP_DirOpenIcon));
    ctiRow_ = common.row(tr("选择 Cti 文件"), cti, browse);
    devices = choices();
    devices->setObjectName("cameraSelection");
    scan = icon_button("scanMvsCameras", tr("刷新相机列表"), prototype_icon("RotateCcw", QColor(0x686e73)));
    deviceRow_ = common.row(tr("选择相机"), devices, scan);
    local = new QLineEdit;
    remote = new QLineEdit;
    local->setObjectName("cameraLocalIp");
    remote->setObjectName("cameraIp");
    for (auto* ip : {local, remote}) { ip->setMaxLength(15); ip->setPlaceholderText("IPv4"); }
    localRow_ = common.row(tr("本机 IP"), local);
    remoteRow_ = common.row(tr("相机 IP"), remote);
    connectRow_ = common.row(tr("连接相机"), connectIp = toggle("cameraConnectionEnabled"));
    common.row(tr("自动重连"), reconnect = toggle("cameraAutoReconnect"));
    common.row(tr("加载用户集1"), loadSet = toggle("cameraLoadUserSet"));
    loadSet->setEnabled(false);
    common.actions({preview = button(tr("实时取流"), "cameraLivePreview"),
        controls.open = button(tr("相机参数"), "cameraProperties"),
        saveSet = button(tr("保存用户集1"), "cameraSaveUserSet")});
    connectionError = common.error();
    connectionError->setObjectName("cameraConnectionError");
    common.group(tr("图像参数"));
    controls.field(tr("图像宽度"), "Width", "cameraWidth");
    controls.field(tr("图像高度"), "Height", "cameraHeight");
    controls.field(tr("像素格式"), "PixelFormat", "cameraPixelFormat");
    controls.field(tr("插值算法类型"), "BayerQuality", "cameraBayerQuality");
    controls.field(tr("帧率"), "AcquisitionFrameRate", "cameraFrameRate");
    controls.field(tr("实际帧率"), "ResultingFrameRate", "cameraActualFrameRate");
    controls.field(tr("曝光模式"), "ExposureAuto", "cameraBaseExposureMode");
    controls.field(tr("曝光时间"), "ExposureTime", "cameraBaseExposure");
    common.group(tr("增益"));
    controls.field(tr("增益"), "Gain", "cameraBaseGain");
    controls.field(tr("增益模式"), "GainAuto", "cameraBaseGainMode");
    controls.gain_lower = controls.field(tr("最小增益"), "AutoGainLowerLimit", "cameraGainLower");
    controls.gain_upper = controls.field(tr("最大增益"), "AutoGainUpperLimit", "cameraGainUpper");
    common.group(QStringLiteral("Gamma"));
    controls.field(tr("Gamma使能"), "GammaEnable", "cameraGammaEnabled");
    controls.field(tr("Gamma"), "Gamma", "cameraGamma");
    controls.field(tr("选择器"), "GammaSelector", "cameraGammaSelector");
    controls.line_heading = common.group(tr("线阵相机参数"));
    controls.line_rate = controls.field(tr("行频"), "AcquisitionLineRate", "cameraLineRate");
    controls.actual_line = controls.field(tr("实际行频"), "ResultingLineRate", "cameraActualLineRate");
    common.group(tr("软件参数"));
    category = choices();
    category->setObjectName("cameraCategory");
    category->addItem(tr("标准面阵相机"), int(CameraCategory::Area));
    category->addItem(tr("智能相机"), int(CameraCategory::Smart));
    category->addItem(tr("线阵相机"), int(CameraCategory::Line));
    common.row(tr("相机类型"), category);
    level_ = choices();
    level_->setObjectName("cameraActiveLevel");
    level_->addItem(tr("高电平有效"), true);
    level_->addItem(tr("低电平有效"), false);
    common.row(tr("有效电平"), level_);
    reconnectSeconds = new QDoubleSpinBox;
    reconnectSeconds->setObjectName("cameraReconnectTimeout");
    reconnectSeconds->setDecimals(3);
    reconnectSeconds->setRange(0.001, std::numeric_limits<int>::max() / 1000.0);
    common.row(tr("断线重连时间 (s)"), reconnectSeconds);
    const auto integer = [](const char* name, int minimum, int maximum) {
        auto* spin = new QSpinBox;
        spin->setObjectName(name);
        spin->setRange(minimum, maximum);
        spin->setKeyboardTracking(false);
        if (!minimum) spin->setSpecialValueText(QStringLiteral("—"));
        return spin;
    };
    timeout = new QDoubleSpinBox;
    timeout->setObjectName("cameraSoftwareTimeout");
    timeout->setDecimals(3);
    timeout->setRange(.001, 60.);
    timeout->setSingleStep(.001);
    timeout->setKeyboardTracking(false);
    common.row(tr("软触发超时 (s)"), timeout);
    common.row(tr("图像缓存数量"), buffer = integer("cameraBufferCapacity", 0, INT_MAX));
    common.row(tr("等待连接时间 (ms)"), connectionWait = integer("cameraLoadWait", 0, INT_MAX));
    common.row(tr("分时频闪拆图"), split = toggle("cameraStrobeSplit"));
    splitRow_ = common.row(tr("拆图数量"), splitCount = integer("cameraSplitCount", 1, 3));
    common.group(tr("设备控制"));
    const auto selector = [](const char* name) {
        auto* field = choices();
        field->setObjectName(name);
        return field;
    };
    using Field = CameraControlField;
    const auto enumeration = [&](const char* name, Field key) {
        auto* box = selector(name);
        connect(box, &QComboBox::activated, this, [this, box, key](int i) {
            if (write_control && box->isEnabled() && i >= 0)
                write_control({key, box->itemData(i).toString().toStdString()});
        });
        return box;
    };
    const auto flag = [&](const char* name, Field key) {
        auto* field = toggle(name);
        connect(field, &QCheckBox::clicked, this, [this,key](bool value) {
            if (write_control) write_control({key, value});
        });
        return field;
    };
    const auto time = [&](const char* name, Field key) {
        auto* field = new QDoubleSpinBox;
        field->setObjectName(name);
        field->setDecimals(3);
        field->setKeyboardTracking(false);
        connect(field, &QDoubleSpinBox::valueChanged, this, [this,field,key](double value) {
            if (write_control && field->isEnabled()) write_control({key, value});
        });
        return field;
    };
    connect(level_, &QComboBox::activated, this, [this](int i) {
        if (write_control && level_->isEnabled() && i >= 0)
            write_control({CameraControlField::ActiveHigh, level_->itemData(i).toBool()});
    });
    common.group(tr("IO控制"), true);
    lineRow_ = common.row(tr("IO选择项"), ioLine = selector("cameraIoLine"));
    modeRow_ = common.row(tr("IO模式"), mode_ = enumeration("cameraIoMode", Field::Mode));
    outputRow_ = common.row(tr("IO输出选择器"), outputLine = selector("cameraOutputLine"));
    sourceRow_ = common.row(tr("IO输出源"), source_ = enumeration("cameraOutputSource", Field::Source));
    invertedRow_ = common.row(tr("反相输出"), inverted_ = flag("cameraOutputInverted", Field::Inverted));
    pulseRow_ = common.row({}, pulse = button(tr("电平触发"), "cameraPulseOutput"));
    pulse->setAccessibleName(tr("电平触发"));
    lightGroup_ = common.group(tr("光源控制"), true);
    lightRow_ = common.row(tr("光源使能"), light_ = flag("cameraLightEnabled", Field::LightEnabled));
    lightModeRow_ = common.row(tr("光源模式"), lightMode_ = enumeration("cameraLightMode", Field::LightMode));
    delayRow_ = common.row(tr("光源延迟时间 (µs)"), lightDelay_ = time("cameraLightDelay", Field::Delay));
    durationRow_ = common.row(tr("光源持续时间 (µs)"), duration_ = time("cameraLightDuration", Field::Duration));
    advanceRow_ = common.row(tr("光源提前时间 (µs)"), advance_ = time("cameraLightAdvance", Field::Advance));
    common.group(tr("自定义参数"));
    common.actions({customPreview = button(tr("实时取流"), "cameraCustomPreview"),
        controls.custom_open = button(tr("相机参数"), "cameraCustomProperties"),
        controls.edit = button(tr("自定义编辑"), "cameraEditFavorites")});
    controls.groups_layout = common.favorites();
    for (auto* action : {controls.open, controls.custom_open})
        connect(action, &QPushButton::clicked, this, [this] { features_->show_properties(); });
    connect(controls.edit, &QPushButton::clicked, this, [this] { features_->edit_groups(); });
    Form trigger;
    tabs->addTab(trigger.scroll, tr("触发设置"));
    trigger.group(tr("触发设置"));
    trigger.row(tr("开始采集"), acquire = toggle("cameraStartAcquisition"));
    trigger.row(tr("触发模式"), triggerMode = toggle("cameraTriggerMode"));
    trigger.row(tr("触发源"), triggerSource = choices());
    triggerSource->setObjectName("cameraTriggerSource");
    delay = new QDoubleSpinBox;
    delay->setObjectName("cameraTriggerDelay");
    delay->setDecimals(3);
    delay->setKeyboardTracking(false);
    trigger.row(tr("触发延迟 (μs)"), delay);
    batchRow_ = trigger.row(tr("条件触发数"), batch = integer("cameraBatchSize", 1, INT_MAX));
    batchWaitRow_ = trigger.row(tr("条件触发超时 (ms)"), batchWait = integer("cameraBatchWait", 1, 60000));
    addWidget(cards = new CameraCardForms(this));
}

CameraManagementForms::~CameraManagementForms()
{
    features_->discard();
    features_->selected.reset();
    if (features_->active) features_->active->reject();
}

void CameraManagementForms::discard_edit() { features_->discard(); }

void CameraManagementForms::show_feature_error(const QString& message)
{
    if (auto* label = features_->tree_error) {
        label->setText(message);
        label->setVisible(!message.isEmpty());
    }
}

void CameraManagementForms::show_method(CameraConnectionMethod type, bool simulated)
{
    methodRow_->setVisible(type != CameraConnectionMethod::GenTL);
    deviceRow_->setVisible(type != CameraConnectionMethod::Ip);
    ctiRow_->setVisible(type == CameraConnectionMethod::GenTL);
    for (auto* row : {localRow_, remoteRow_, connectRow_}) row->setVisible(type == CameraConnectionMethod::Ip);
    gentl->setEnabled(!simulated);
    method->setEnabled(!simulated);
    scan->setVisible(!simulated);
}

void CameraManagementForms::show_camera(const CameraDraft* draft)
{
    discard_edit();
    features_->selected = draft ? draft->id : std::nullopt;
    if (features_->active) features_->active->reject();
    if (!draft) { setCurrentWidget(blank_); return; }
    if (draft->card) { setCurrentWidget(cards); return; }
    setCurrentWidget(tabs);
    for (auto* field : {batch, batchWait, buffer, connectionWait}) {
        const QSignalBlocker block(field);
        field->clearFocus();
    }
    tabs->setCurrentIndex(0);
    for (int i = 0; i < tabs->count(); ++i) {
        auto* scroll = static_cast<QScrollArea*>(tabs->widget(i));
        scroll->ensureVisible(0, 0, 0, 0);
    }
    reconnect->setChecked(draft->connection.auto_reconnect);
    const QSignalBlocker policy(reconnectSeconds);
    reconnectSeconds->setValue(draft->connection.reconnect_timeout.count() / 1000.0);
}

void CameraManagementForms::show_controls(const CameraDraft& draft, const CameraReadback* live, bool editable, bool pending)
{
    const auto type = draft.base.setup.profile.category;
    const bool smart = type == CameraCategory::Smart;
    const bool writable = editable && !pending;
    const bool available = live && !pending && live->capabilities.stream_use != CameraStreamUse::Production &&
        live->capabilities.stream_use != CameraStreamUse::Preview;
    const bool hardware = available && editable && live->capabilities.role != CameraAccessRole::MulticastMonitor;
    category->setCurrentIndex(category->findData(int(type)));
    category->setEnabled(writable);
    const auto& counts = features_->capabilities.strobe_counts;
    const bool mapped = !counts.empty();
    split->setChecked(draft.strobe != 0);
    split->setEnabled(writable && (draft.strobe || mapped));
    splitRow_->setVisible(draft.strobe != 0);
    {
        const QSignalBlocker block(splitCount);
        const bool supported = std::ranges::find(counts, draft.strobe) != counts.end();
        const auto [first,last] = std::ranges::minmax_element(counts);
        splitCount->setRange(supported ? int(*first) : 1, supported ? int(*last) : 3);
        splitCount->setValue(int(draft.strobe));
        splitCount->setEnabled(writable && supported && counts.size() > 1);
        splitCount->setToolTip(draft.strobe && !supported ? tr("当前设备未确认该拆图数量。") : QString{});
    }

    const CameraControlState empty;
    const auto& io = live ? live->io : empty;
    const auto fill = [](QComboBox* box, const std::vector<std::string>& values, const std::string& selected,
                         bool enabled, bool upper = false, bool lower = false) {
        if (!box->view()->isVisible()) {
            const QSignalBlocker block(box);
            box->clear();
            for (const auto& value : values) {
                const auto key = QString::fromStdString(value);
                box->addItem(upper ? key.toUpper() : lower ? key.toLower() : key, key);
            }
            const auto current = QString::fromStdString(selected);
            if (!enabled && !current.isEmpty() && box->findData(current) < 0) box->addItem(current, current);
            box->setCurrentIndex(box->findData(current));
        }
        box->setEnabled(enabled && !values.empty());
    };
    for (auto* row : {lineRow_, modeRow_}) row->setVisible(!smart);
    for (auto* row : {outputRow_, sourceRow_, lightGroup_, lightRow_}) row->setVisible(smart);
    fill(ioLine, io.lines, io.line, available && !smart);
    fill(outputLine, io.outputs, io.line, available && smart);
    const auto enumeration = [&](QComboBox* box, CameraControlField key, bool visible) {
        const auto* field = camera_control_field(io, key);
        const auto* value = field ? std::get_if<std::string>(&field->current) : nullptr;
        fill(box, value ? field->choices : std::vector<std::string>{}, value ? *value : std::string{},
             visible && hardware && value && field->writable, key == CameraControlField::Source, key != CameraControlField::Source);
    };
    const auto flag = [&](QCheckBox* box, CameraControlField key, bool visible) {
        const auto* field = camera_control_field(io, key);
        const auto* value = field ? std::get_if<bool>(&field->current) : nullptr;
        box->setTristate(!value);
        box->setCheckState(value ? (*value ? Qt::Checked : Qt::Unchecked) : Qt::PartiallyChecked);
        box->setEnabled(visible && hardware && value && field->writable);
        return value && *value;
    };
    using enum CameraControlField;
    enumeration(mode_, Mode, !smart);
    enumeration(source_, Source, smart);
    const auto* level = camera_control_field(io, ActiveHigh);
    const auto* high = level ? std::get_if<bool>(&level->current) : nullptr;
    level_->setCurrentIndex(high ? level_->findData(*high) : -1);
    level_->setEnabled(hardware && high && level->writable);
    const bool software = smart && source_->currentData().toString() == "SoftwareTrigger";
    invertedRow_->setVisible(software);
    pulseRow_->setVisible(software);
    flag(inverted_, Inverted, software);
    pulse->setEnabled(software && hardware && io.can_pulse && !io.line.empty());
    const bool lit = flag(light_, LightEnabled, smart) && smart;
    lightModeRow_->setVisible(lit);
    enumeration(lightMode_, LightMode, lit);
    const bool strobe = lit && lightMode_->currentData().toString() == "Strobe";
    const auto timing = [&](QWidget* row, QDoubleSpinBox* spin, CameraControlField key) {
        const auto* field = camera_control_field(io, key);
        const auto* value = field ? std::get_if<double>(&field->current) : nullptr;
        const bool visible = strobe || (lit && key != Delay && value && field->writable);
        row->setVisible(visible);
        const bool enabled = visible && hardware && value && field->writable && field->minimum && field->maximum;
        const QSignalBlocker block(spin);
        if (!spin->hasFocus() || !enabled) {
            spin->setSpecialValueText(value ? QString{} : QStringLiteral("—"));
            spin->setRange(value ? field->minimum.value_or(*value) : 0., value ? field->maximum.value_or(*value) : 0.);
            spin->setSingleStep(value && field->increment > 0. ? field->increment : 1.);
            spin->setValue(value ? *value : 0.);
        }
        spin->setEnabled(enabled);
    };
    timing(delayRow_,lightDelay_,Delay);
    timing(durationRow_,duration_,Duration);
    timing(advanceRow_,advance_,Advance);
}

void CameraManagementForms::show_readback(const CameraDraft& draft, const CameraReadback* live, bool editable, bool pending)
{
    const auto& setup = draft.base.setup;
    auto& controls = *features_;
    controls.capabilities = live ? live->capabilities : CameraCapabilities{};
    auto& caps = controls.capabilities;
    // The SDK restores its selector after each request. A generic property
    // read may therefore describe a different line from the one being edited.
    if (live) {
        const auto& io = live->io;
        for (auto& feature : caps.features) {
            if (!camera_control_legacy_key(feature.key)) continue;
            feature.writable = false;
            if (feature.key == "LineSelector") {
                feature.current = io.line;
                feature.readable = !io.line.empty();
                continue;
            }
            if (feature.key.starts_with("Line")) feature.readable = false;
            for (const auto* field : {&io.mode, &io.source, &io.inverted, &io.active_high, &io.light_enabled,
                                      &io.light_mode, &io.delay_us, &io.duration_us, &io.advance_us}) {
                if (!*field || (*field)->key != feature.key || (*field)->current.index() != feature.current.index()) continue;
                const auto groupName = feature.category;
                feature = **field;
                feature.category = groupName;
                feature.writable = false;
                break;
            }
            if (feature.key == "ActiveHigh" && !io.active_high) feature.readable = false;
        }
    }
    if (live && live->acquiring && caps.stream_use == CameraStreamUse::Idle) caps.stream_use = CameraStreamUse::Manual;
    controls.editable = editable;
    controls.pending = pending;
    controls.update_groups(setup.profile.favorites);
    controls.refresh();
    controls.edit->setEnabled(editable && !pending);
    const bool has_features = std::ranges::any_of(caps.features, &CameraFeature::readable);
    controls.open->setEnabled(has_features && !pending);
    controls.custom_open->setEnabled(has_features && !pending);
    const auto gain = std::ranges::find(caps.features, "GainAuto", &CameraFeature::key);
    const bool continuous = gain != caps.features.end() && gain->readable &&
        gain->current == CameraFeatureValue{std::string("Continuous")};
    controls.gain_lower->setVisible(continuous);
    controls.gain_upper->setVisible(continuous);
    const bool line = std::ranges::any_of(caps.features, [](const auto& feature) {
        return feature.key == "AcquisitionLineRate" || feature.key == "ResultingLineRate";
    });
    for (auto* row : {controls.line_heading, controls.line_rate, controls.actual_line})
        row->setVisible(setup.profile.category == CameraCategory::Line || (line && setup.profile.category == CameraCategory::Area));
    loadSet->setChecked(setup.load_user_set);
    show_controls(draft, live, editable, pending);
    const bool writable = editable && !pending;
    const auto number = [](auto* field, auto value, bool enabled) {
        const QSignalBlocker block(field);
        if (!field->hasFocus() || !enabled) field->setValue(value);
        field->setEnabled(enabled);
    };
    const auto acquisition = draft.acquisition.value_or(CameraAcquisitionSettings{});
    number(buffer, static_cast<int>(setup.profile.buffer_capacity), writable);
    number(connectionWait, static_cast<int>(setup.profile.load_wait_ms), writable);
    number(timeout, acquisition.timeout.count() / 1000., writable && acquisition.mode == core::CameraMode::Software);
    acquire->setChecked(live && live->acquiring);
    const auto mode = caps.trigger_mode.value_or(acquisition.mode);
    const bool hardware = mode == core::CameraMode::Hardware;
    const bool triggered = hardware || mode == core::CameraMode::Software;
    const bool can_write = writable && live && caps.trigger_writable && !live->acquiring &&
        caps.stream_use == CameraStreamUse::Idle && caps.role != CameraAccessRole::MulticastMonitor;
    triggerMode->setChecked(triggered);
    triggerMode->setEnabled(can_write && (triggered || caps.trigger_software || !caps.trigger_lines.empty()));
    triggerMode->setToolTip(live && (live->acquiring || caps.stream_use != CameraStreamUse::Idle)
        ? tr("请先停止采集或预览。") : QString{});
    if (!triggerSource->view()->isVisible()) {
        const QSignalBlocker block(triggerSource);
        triggerSource->clear();
        if (caps.trigger_software) triggerSource->addItem(QStringLiteral("SOFTWARE"), QStringLiteral("Software"));
        for (const auto& input : caps.trigger_lines)
            triggerSource->addItem(QString::fromStdString(input), QString::fromStdString(input));
        auto source = caps.trigger_source.value_or(hardware ? draft.base.trigger_line.value_or("") : "Software");
        const auto key = QString::fromStdString(source);
        if (triggered && !can_write && !key.isEmpty() && triggerSource->findData(key) < 0)
            triggerSource->addItem(key == "Software" ? QStringLiteral("SOFTWARE") : key, key);
        triggerSource->setCurrentIndex(triggered ? triggerSource->findData(key) : -1);
    }
    triggerSource->setEnabled(triggered && can_write && triggerSource->count() > 0);
    const auto actual = caps.trigger_delay_us;
    if (!delay->hasFocus() || !can_write) {
        const QSignalBlocker block(delay);
        delay->setSpecialValueText(actual && hardware ? QString{} : QStringLiteral("—"));
        delay->setRange(std::max(0., caps.trigger_delay.minimum.value_or(0.)),
                        caps.trigger_delay.maximum.value_or(actual.value_or(0.)));
        delay->setValue(actual && hardware ? *actual : delay->minimum());
    }
    delay->setEnabled(can_write && hardware && actual && caps.trigger_delay.maximum.has_value());
    batchRow_->setVisible(hardware);
    batchWaitRow_->setVisible(hardware);
    number(batch, setup.batch_size, writable && hardware);
    number(batchWait, static_cast<int>(setup.batch_wait.count()), writable && hardware);
}
} // namespace visionpro::ui
