#pragma once

#include <QStringList>
#include <vector>

class QSettings;

namespace visionpro::ui {

struct SwitchRow {
    QString id, path, command;
    bool enabled{};
    bool operator==(const SwitchRow&) const = default;
};

struct SwitchTable {
    QStringList endpoints;
    std::vector<SwitchRow> rows;
    bool operator==(const SwitchTable&) const = default;
};

// Empty text indicates a valid table. Disabled rows are retained, but cannot
// introduce ambiguous commands that become active on a later edit.
QString validate_switch_table(const SwitchTable& table);
QString read_switch_table(QSettings* settings, SwitchTable& table);
QString write_switch_table(QSettings* settings, const SwitchTable& table);

} // namespace visionpro::ui
