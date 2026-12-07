#include "blob_component_contract.hpp"

#include <visionpro/core/schema_id_factory.hpp>

namespace visionpro::tools::vision {
namespace {
using namespace core;
constexpr std::uint32_t schema_version = 1;

template<SchemaIdentity Id>
Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }
} // namespace

core::DataType blob_component_type()
{
    const auto integer = DataType::integer();
    const auto point = DataType::point2d();
    const auto bounds = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.image.blob.bounds"), schema_version,
        {{key<FieldId>("origin"), point}, {key<FieldId>("width"), integer}, {key<FieldId>("height"), integer}}));
    return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.image.blob.component"), schema_version,
        {{key<FieldId>("area_pixels"), integer}, {key<FieldId>("centroid"), point}, {key<FieldId>("bounds"), bounds}}));
}

} // namespace visionpro::tools::vision
