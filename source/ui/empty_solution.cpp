#include "empty_solution.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/solution_file.hpp>

#include <QObject>

namespace visionpro::ui {

core::Result<workflow::Solution> make_empty_solution(std::string name)
{
    using namespace core;
    const auto solution = IdFactory::generate<SolutionId>();
    if (const auto* failure = std::get_if<Diagnostic>(&solution)) { return *failure; }
    const auto flow = IdFactory::generate<WorkflowId>();
    if (const auto* failure = std::get_if<Diagnostic>(&flow)) { return *failure; }
    const auto schema = std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>("visionpro.editor.workflow"));
    const auto pixels = std::get<CoordinateSystemId>(SchemaIdFactory::parse<CoordinateSystemId>("visionpro.image.pixels"));
    workflow::Workflow initial{std::get<WorkflowId>(flow), QObject::tr("流程").toStdString(), {schema, 1, {}, {}, {}},
        {}, {}, {}, {}, {}, true, {}};
    return workflow::Solution{std::get<SolutionId>(solution), std::move(name), infrastructure::solution_format_version, 1,
        {std::move(initial)}, {}, {}, {}, {
            {pixels, CoordinateKind::Image, MeasurementUnit::Pixel, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}
        }, {}};
}

} // namespace visionpro::ui
