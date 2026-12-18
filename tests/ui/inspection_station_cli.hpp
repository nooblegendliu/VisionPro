#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>

#include <cstdint>
#include <filesystem>
#include <optional>

namespace visionpro::ui::test_station {

struct Reading {
    QString part;
    QString product;
    qint64 count;
    double area;
    QByteArray message;
    QImage image;
};

struct ModbusTcp {
    std::uint32_t response_timeout_ms;
};

void prepare_copy(const std::filesystem::path& sample, const std::filesystem::path& directory, int index, int port,
    std::optional<ModbusTcp> plc = std::nullopt);
Reading run_cli(const std::filesystem::path& sample, int index);

} // namespace visionpro::ui::test_station
