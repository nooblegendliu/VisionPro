#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../infrastructure/communication_loopback.hpp"
#include "inspection_station_cli.hpp"
#include "production_tool_catalog.hpp"

#include <visionpro/infrastructure/solution_file.hpp>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>

namespace visionpro::ui::test_station {
namespace {
using test::loopback::check;
using test::loopback::take;

QJsonObject produced(const QJsonArray& outputs)
{
    QJsonObject values;
    for (const QJsonValue output : outputs) {
        if (output["status"] == "Produced") {
            const auto id = output["id"].toString();
            check(!values.contains(id), "Duplicate station output.");
            values.insert(id, output["value"]);
        }
    }
    return values;
}

QJsonObject run_solution(const QTemporaryDir& scratch)
{
    QProcess cli;
    cli.setWorkingDirectory(scratch.path());
    QFile report(scratch.filePath("report.json"));
    cli.setStandardOutputFile(report.fileName());
    cli.start(QString::fromUtf8(VISIONPRO_TEST_CLI), {"run-solution", "--solution", scratch.filePath("solution.json")});
    if (!cli.waitForFinished(15000) || cli.exitStatus() != QProcess::NormalExit || cli.exitCode() != 0) {
        throw std::runtime_error("Station CLI failed: " + cli.errorString().toStdString() + " "
            + cli.readAllStandardError().toStdString());
    }
    check(report.open(QIODevice::ReadOnly), "Missing station CLI report.");
    const auto result = QJsonDocument::fromJson(report.readAll()).object();
    const auto runs = result["runs"].toArray();
    check(result["status"] == "Succeeded" && runs.size() == 1 && runs.first()["status"] == "Succeeded",
        "Expected one successful station workflow in CLI report.");
    return runs.first().toObject();
}
} // namespace

void prepare_copy(const std::filesystem::path& sample, const std::filesystem::path& directory, int index, int port,
    std::optional<ModbusTcp> plc)
{
    using namespace core;
    std::filesystem::copy_file(sample / "solution.json", directory / "solution.json");
    std::filesystem::copy(sample / "images", directory / "images", std::filesystem::copy_options::recursive);
    const auto registry = take(app::make_production_tool_registry());
    const auto document = take(infrastructure::load_solution(directory, registry));
    auto draft = document.solution();
    bool device = false, sequence = false;
    for (auto& resource : draft.resources) {
        if (auto* images = std::get_if<ImageSequenceResource>(&resource.location)) {
            const auto* files = std::get_if<std::vector<ResourcePath>>(&images->selection);
            check(!sequence && files && index >= 0 && static_cast<std::size_t>(index) < files->size(),
                "Invalid station sequence or index.");
            images->initial_index = static_cast<std::size_t>(index);
            sequence = true;
        } else if (auto* tcp = std::get_if<DeviceResource>(&resource.location)) {
            auto endpoint = take(infrastructure::communication_endpoint(resource));
            check(!device && tcp->adapter.text() == "visionpro.tcp" && endpoint.host == "127.0.0.1"
                && port > 0 && port <= 65535, "Expected one station loopback TCP client.");
            if (plc) {
                using namespace infrastructure;
                check(draft.send_definitions.size() == 1 && draft.send_definitions.front().device == resource.id,
                    "The station needs one send definition for its PLC.");
                PlcAddressItem item{take(IdFactory::generate<PlcAddressId>()), "托盘检测结果", PlcFunction::WriteMultiple, 24};
                item.quantity = 32;
                item.value_type = PlcValueType::String;
                item.encoding = PlcTextEncoding::Ascii;
                item.order = PlcByteOrder::ABCD;
                item.response_timeout_ms = plc->response_timeout_ms;
                tcp->adapter = take(SchemaIdFactory::parse<SchemaId>("visionpro.modbus.tcp"));
                tcp->configuration = take(communication_config("127.0.0.1", port, 1, CommunicationSettings{}, std::vector{item}));
                auto& definition = draft.send_definitions.front();
                definition.address = item.id;
                definition.direct_separator.reset();
                definition.timeout_ms = plc->response_timeout_ms + 1500;
            } else {
                endpoint.port = static_cast<std::uint16_t>(port);
                tcp->configuration = take(infrastructure::communication_config(endpoint));
            }
            device = true;
        } else if (auto* path = std::get_if<OutputPathResource>(&resource.location)) {
            const auto& out = path->directory;
            check(out.base == PathBase::SolutionDirectory && (out.path == "results/OK" || out.path == "results/NG"
                || out.path == "results/unclassified"), "Station archive must stay in the temporary copy.");
        }
    }
    check(sequence && device, "Missing station sequence or device.");
    take(infrastructure::save_solution(document, draft));
}

Reading run_cli(const std::filesystem::path& sample, int index)
{
    QTemporaryDir scratch;
    check(scratch.isValid(), "Could not create the station CLI directory.");
    test::loopback::Listener listener;
    prepare_copy(sample, std::filesystem::path(scratch.path().toStdU16String()), index, ntohs(listener.address.sin_port));
    const auto run = run_solution(scratch);
    const auto values = produced(run["public_result"]["outputs"].toArray());
    const auto part = values["part_id"].toString();
    const auto verdict = values["product"].toObject();
    const auto product = verdict["member"].toString();
    bool numeric = false;
    const auto count = values["count"].toString().toLongLong(&numeric);
    const auto message = values["message"].toString().toUtf8();
    check(values.size() == 5 && !part.isEmpty() && verdict["schema"] == "visionpro.judgement"
        && verdict["version"].toInt() == 1 && (product == "OK" || product == "NG")
        && numeric && values["area"].isDouble() && message.endsWith("\r\n"), "Invalid CLI public results.");

    // Read to EOF after the process exits, including any duplicate or trailing bytes.
    const auto peer = listener.accept_client();
    QByteArray wire;
    char bytes[256];
    for (;;) {
        const auto received = recv(peer.value, bytes, sizeof(bytes), 0);
        check(received != SOCKET_ERROR, "Could not read the station CLI TCP stream.");
        if (!received) { break; }
        wire.append(bytes, received);
    }
    check(wire == message && !listener.has_client(), "Station CLI TCP bytes differ from the published message.");

    QImage image;
    for (const QJsonValue node : run["nodes"].toArray()) {
        const auto outputs = produced(node["outputs"].toArray());
        if (!outputs.contains("rendered_name")) { continue; }
        const QDir directory(outputs["rendered_path"].toString());
        const auto name = outputs["rendered_name"].toString();
        check(image.isNull() && directory == QDir(scratch.filePath("results/" + product))
            && name.startsWith(part + "-" + product + "-") && name.endsWith(".png"), "Invalid CLI archive receipt.");
        check(image.load(directory.filePath(name), "PNG"), "Could not decode the CLI annotation PNG.");
    }
    check(image.size() == QSize(640, 480), "Missing or wrong-sized CLI annotation.");
    return {part, product, count, values["area"].toDouble(), wire, image.convertToFormat(QImage::Format_RGB888)};
}

} // namespace visionpro::ui::test_station
