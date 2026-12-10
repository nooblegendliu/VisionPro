#pragma once

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/value.hpp>

#include <array>
#include <span>

// Persisted v1 records used by the sending tool and offline solution migration.
namespace visionpro::core::send_data_schema {

template<SchemaIdentity Id> inline Id schema_key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

inline constexpr auto destinations = std::to_array<std::string_view>({"Device", "Queue", "GlobalVariables"});
inline constexpr auto devices = std::to_array<std::string_view>({"TcpRaw", "ModbusSingleRegister"});
inline constexpr auto operations = std::to_array<std::string_view>({"Original", "ToString", "Substring", "ToReal"});
inline constexpr auto endings = std::to_array<std::string_view>({"End", "Count", "Marker"});
inline constexpr auto type_names = std::to_array<std::string_view>({
    "Integer", "Real", "String", "IntegerList", "RealList", "StringList", "Binary", "Record"});

inline DataType enumeration(std::string_view name, std::span<const std::string_view> values)
{
    std::vector<EnumMember> members;
    for (auto value : values) { members.push_back({schema_key<EnumMemberId>(value), std::string(value)}); }
    return std::get<DataType>(DataType::enumeration(schema_key<SchemaId>(std::string("visionpro.communication.send_data") + "." + std::string(name)), 1, members));
}

inline DataType record(std::string_view name, std::initializer_list<std::pair<std::string_view, DataType>> members)
{
    std::vector<FieldSchema> fields;
    for (const auto& [id, type] : members) { fields.push_back({schema_key<FieldId>(id), type}); }
    return std::get<DataType>(DataType::record(schema_key<SchemaId>(std::string("visionpro.communication.send_data") + "." + std::string(name)), 1, fields));
}

struct Types {
    DataType destination = enumeration("Destination", destinations);
    DataType device = enumeration("DeviceMode", devices);
    DataType operation = enumeration("Processing", operations);
    DataType ending = enumeration("SliceEnd", endings);
    DataType value_type = enumeration("ValueType", type_names);
    DataType field = record("Field", {{"id", DataType::string()}, {"type", value_type}});
    DataType schema = record("QueueSchema", {{"id", DataType::string()}, {"version", DataType::integer()}, {"fields", DataType::list(field)}});
    DataType row = record("Row", {{"id", DataType::string()}, {"type", value_type}, {"field", DataType::optional(DataType::string())},
        {"optional", DataType::boolean()}, {"processing", operation}, {"precision", DataType::integer()},
        {"separator", DataType::string()}, {"start", DataType::integer()}, {"end", ending},
        {"count", DataType::integer()}, {"marker", DataType::string()}});
    DataType settings = record("Settings", {{"destination", destination}, {"device_mode", device}, {"ignore_invalid", DataType::boolean()},
        {"string_hex", DataType::boolean()}, {"timeout_ms", DataType::integer()}, {"register_address", DataType::integer()},
        {"whole_record", DataType::boolean()}, {"explicit_correlation", DataType::boolean()},
        {"queue_schema", DataType::optional(schema)}, {"rows", DataType::list(row)}});
};

inline const Types& types() { static const Types value; return value; }

} // namespace visionpro::core::send_data_schema
