#pragma once

#include <visionpro/workflow/model.hpp>

#include <QString>
#include <functional>
#include <map>

class QTabBar;
class QVBoxLayout;

namespace visionpro::ui {

// Presentation is deliberately separate from the executable tool contract.
// A section consumes only fields retained by specialize_tool for this node.
enum class ConfigPage { Basic, Run, Result, Render, Storage, Advanced, Help };
enum class ConfigSection {
    Inputs, Parameters, Resources, ImageInput, Region, Judgement, Graphics, Upstream,
    ImageSource, ImageOutput, ConditionTable, BranchRoutes, FormatRules, SendTargets, Receipt,
    PreviewValue, NodeProperties, OutputHelp
};
enum class FieldEditor { Automatic, Toggle };
struct FieldPresentation {
    core::ParameterId id;
    FieldEditor editor{FieldEditor::Automatic};
    QString help;
    int step{1};
    std::optional<core::EnumMemberId> legacy_choice;
    QString control_name;
};
struct ConfigSectionSpec {
    ConfigSection kind;
    QString title;
    std::vector<FieldPresentation> fields;
    QString disclosure;
    bool initially_open{true};
    std::optional<core::OutputId> result;
};
struct ConfigPageSpec {
    ConfigPage id;
    QString title;
    std::vector<ConfigSectionSpec> sections;
};
struct ModuleEditorSpec {
    std::vector<ConfigPageSpec> pages;
    bool image_preview{};
    bool active_debug{};
    bool registered{};
    ConfigPageSpec& add(ConfigPage id, QString title);
    [[nodiscard]] const ConfigPageSpec* find(ConfigPage id) const;
};

class ModuleEditorRegistry {
public:
    [[nodiscard]] static ModuleEditorSpec describe(const core::ToolDescriptor& active,
        const workflow::Node& node, bool pinned);
    [[nodiscard]] static core::Result<std::monostate> initialize(
        workflow::Solution& draft, workflow::Node& node, const core::ToolDescriptor& tool);
};

// Layout pointers are valid only while the current scroll content exists.
class ModuleConfigBuilder {
public:
    ModuleConfigBuilder(QTabBar& tabs, QVBoxLayout& root, const ModuleEditorSpec& spec, bool restore);
    QVBoxLayout& page(ConfigPage id) const;
    using SectionBuilder = std::function<void(QVBoxLayout&, const ConfigSectionSpec&)>;
    void populate(const ModuleEditorSpec& spec, const SectionBuilder& build) const;
private:
    std::map<ConfigPage, QVBoxLayout*> pages_;
};

} // namespace visionpro::ui
