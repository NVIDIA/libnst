// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "schema_database.h"
#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <tuple>
#include <utility>
#include "protocol.h"
#include "throw_error.h"

namespace nst
{

static constexpr uint32_t SUPPORTED_FORMAT_VERSION = 1;
static constexpr uint32_t MAX_SCHEMA_ID = 0x0FFFFFFFU;
static constexpr size_t MAX_SENSORS_PER_ROOT = 1000000;


static Nst::Precision parse_precision(std::string_view type)
{
    static constexpr std::array<std::pair<std::string_view, Nst::Precision>, 10> TYPES = {
        {
         { "byte", Nst::Precision::BYTE },
         { "bool", Nst::Precision::BOOL },
         { "int16", Nst::Precision::INT16 },
         { "uint16", Nst::Precision::UINT16 },
         { "int32", Nst::Precision::INT32 },
         { "uint32", Nst::Precision::UINT32 },
         { "int64", Nst::Precision::INT64 },
         { "uint64", Nst::Precision::UINT64 },
         { "float32", Nst::Precision::FLOAT32 },
         { "float64", Nst::Precision::FLOAT64 },
         }
    };
    for(const auto &[name, precision] : TYPES)
    {
        if(name == type)
            return precision;
    }
    throw_error("unknown sensor Type '{}'", type);
}


static SensorUnit parse_unit(std::string_view unit)
{
    const auto dot = unit.find('.');
    const auto unit_namespace = unit.substr(0, dot);
    const auto name = dot == std::string_view::npos ? std::string_view() : unit.substr(dot + 1);
    if(unit_namespace == "pldm")
    {
        for(const auto value : protocol::EnumValuesPLDMSensorUnits())
        {
            if(name == protocol::EnumNamePLDMSensorUnits(value))
                return static_cast<PLDMSensorUnits>(value);
        }
    }
    else if(unit_namespace == "gpumgmt")
    {
        for(const auto value : protocol::EnumValuesGPUMgmtUnits())
        {
            if(name == protocol::EnumNameGPUMgmtUnits(value))
                return static_cast<GPUMgmtUnits>(value);
        }
    }
    throw_error("unknown sensor Unit '{}'", unit);
}


static void validate_instance_id(std::string_view id)
{
    if(id.empty() || id.find('/') != std::string_view::npos)
        throw_error("instance id '{}' must be non-empty and must not contain '/'", id);
}


static const nst::schemadb::v1::ChildDevice *find_child_device(const nst::schemadb::v1::DeviceSchema &schema, std::string_view id)
{
    if(!schema.ChildDevices())
        return nullptr;
    for(const auto *device : *schema.ChildDevices())
    {
        if(device->Id()->string_view() == id)
            return device;
    }
    return nullptr;
}


static void append_json_string(std::string &out, std::string_view text)
{
    out += '"';
    for(const char c : text)
    {
        if(c == '"' || c == '\\')
        {
            out += '\\';
            out += c;
        }
        else if(static_cast<unsigned char>(c) < 0x20)
            fmt::format_to(std::back_inserter(out), "\\u{:04x}", static_cast<unsigned>(c));
        else
            out += c;
    }
    out += '"';
}


// Writes the 16 wire bytes of a DeviceURN, each field little-endian, as UUID text
static void append_uuid(std::string &out, const DeviceURN &urn)
{
    std::array<uint8_t, 16> bytes{};
    for(size_t index = 0; index < 4; ++index)
    {
        bytes[index] = static_cast<uint8_t>(urn.iana_id >> (8U * index));
        bytes[4 + index] = static_cast<uint8_t>(urn.schema_id >> (8U * index));
    }
    for(size_t index = 0; index < 8; ++index)
        bytes[8 + index] = static_cast<uint8_t>(urn.device_id >> (8U * index));
    for(size_t index = 0; index < bytes.size(); ++index)
    {
        if(index == 4 || index == 6 || index == 8 || index == 10)
            out += '-';
        fmt::format_to(std::back_inserter(out), "{:02x}", bytes[index]);
    }
}


static void append_json_member(std::string &out, std::string_view key, const flatbuffers::String *value)
{
    if(!value)
        return;
    fmt::format_to(std::back_inserter(out), ",\"{}\":", key);
    append_json_string(out, value->string_view());
}


std::shared_ptr<const SchemaDatabase> SchemaDatabase::Load(const std::string &path)
{
    return SchemaDatabaseP::Load(path);
}


std::shared_ptr<const SchemaDatabaseP> SchemaDatabaseP::Load(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    if(!file)
        throw_error("cannot open schema database file '{}'", path);
    std::vector<uint8_t> buffer{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    if(file.bad())
        throw_error("cannot read schema database file '{}'", path);
    return Parse(std::move(buffer));
}


std::shared_ptr<const SchemaDatabaseP> SchemaDatabaseP::Parse(std::vector<uint8_t> buffer)
{
    // The constructor is private, which std::make_shared cannot reach
    return std::shared_ptr<const SchemaDatabaseP>(new SchemaDatabaseP(std::move(buffer)));
}


SchemaDatabaseP::SchemaDatabaseP(std::vector<uint8_t> buffer)
    : _buffer(std::move(buffer))
{
    flatbuffers::Verifier verifier(_buffer.data(), _buffer.size());
    if(!nst::schemadb::v1::VerifySchemaDatabaseBuffer(verifier))
        throw_error("not a valid schema database file");
    _database = nst::schemadb::v1::GetSchemaDatabase(_buffer.data());
    if(_database->FormatVersion() != SUPPORTED_FORMAT_VERSION)
        throw_error("unsupported schema database FormatVersion {}", _database->FormatVersion());

    SpecSensors specs;
    for(const auto *spec : *_database->SensorSpecs())
    {
        const SchemaSensor sensor{ 0, parse_precision(spec->Type()->string_view()), parse_unit(spec->Unit()->string_view()) };
        if(!specs.emplace(spec->Id(), sensor).second)
            throw_error("duplicate SensorSpec Id {}", spec->Id());
    }

    Schemas schemas;
    for(const auto *schema : *_database->DeviceSchemas())
    {
        if(schema->Id() > MAX_SCHEMA_ID)
            throw_error("DeviceSchema Id {} exceeds 28 bits", schema->Id());
        if(!schemas.emplace(schema->Id(), schema).second)
            throw_error("duplicate DeviceSchema Id {}", schema->Id());
        if((!schema->Sensors() || schema->Sensors()->size() == 0) && (!schema->ChildDevices() || schema->ChildDevices()->size() == 0))
            throw_error("DeviceSchema {} has neither Sensors nor ChildDevices", schema->Id());

        if(!schema->Sensors())
            continue;
        std::set<std::string_view> names;
        for(const auto *sensor : *schema->Sensors())
        {
            if(!names.insert(sensor->Name()->string_view()).second)
                throw_error("duplicate sensor Name '{}' in DeviceSchema {}", sensor->Name()->string_view(), schema->Id());
            if(sensor->Status() != nst::schemadb::v1::SensorStatus_active && sensor->Status() != nst::schemadb::v1::SensorStatus_retired)
                throw_error("unknown sensor Status {} for '{}' in DeviceSchema {}", static_cast<unsigned>(sensor->Status()), sensor->Name()->string_view(), schema->Id());
            if(specs.count(sensor->SensorSpec()) == 0)
                throw_error("sensor '{}' in DeviceSchema {} references unknown SensorSpec {}", sensor->Name()->string_view(), schema->Id(), sensor->SensorSpec());
        }
    }
    for(const auto *schema : *_database->DeviceSchemas())
    {
        if(!schema->ChildDevices())
            continue;
        std::set<std::string_view> ids;
        for(const auto *child : *schema->ChildDevices())
        {
            if(!ids.insert(child->Id()->string_view()).second)
                throw_error("duplicate ChildDevice Id '{}' in DeviceSchema {}", child->Id()->string_view(), schema->Id());
            if(schemas.count(child->SchemaId()) == 0)
                throw_error("ChildDevice '{}' in DeviceSchema {} references unknown DeviceSchema {}", child->Id()->string_view(), schema->Id(), child->SchemaId());
        }
    }

    std::set<std::string_view> instance_ids;
    std::set<uint32_t> bound_schemas;
    const auto *instances = _database->Instances();
    for(flatbuffers::uoffset_t i = 0; instances && i < instances->size(); ++i)
    {
        const auto *instance = instances->Get(i);
        const auto id = instance->Id()->string_view();
        validate_instance_id(id);
        if(!instance_ids.insert(id).second)
            throw_error("duplicate Instance Id '{}'", id);
        const auto schema = schemas.find(instance->SchemaId());
        if(schema == schemas.end())
            throw_error("Instance '{}' references unknown DeviceSchema {}", id, instance->SchemaId());
        if(!bound_schemas.insert(instance->SchemaId()).second)
            throw_error("Instance '{}' is a second root instance of DeviceSchema {}", id, instance->SchemaId());

        Root root{ make_device_urn(_database->IanaId(), instance->SchemaId(), 0).schema_id, schema->second, instance, {}, {} };
        root.sensors.reserve(CountSensors(*schema->second, instance->ChildInstances(), schemas));
        AddSensors(root, *schema->second, instance->SensorIdBase(), {}, specs);
        AddChildren(root, *schema->second, instance->ChildInstances(), {}, schemas, specs);
        IndexSensors(root);
        _roots.push_back(std::move(root));
    }
    for(const auto &[schema_id, schema] : schemas)
    {
        if(bound_schemas.count(schema_id) != 0)
            continue;
        Root root{ make_device_urn(_database->IanaId(), schema_id, 0).schema_id, schema, nullptr, {}, {} };
        root.sensors.reserve(CountSensors(*schema, nullptr, schemas));
        AddSensors(root, *schema, 0, {}, specs);
        IndexSensors(root);
        _roots.push_back(std::move(root));
    }
    std::sort(_roots.begin(), _roots.end(), [](const Root &lhs, const Root &rhs) { return lhs.packed_schema_id < rhs.packed_schema_id; });
}


size_t SchemaDatabaseP::CountSensors(const nst::schemadb::v1::DeviceSchema &schema, const ChildInstances *children, const Schemas &schemas)
{
    size_t count = schema.Sensors() ? schema.Sensors()->size() : 0;
    if(count > MAX_SENSORS_PER_ROOT)
        throw_error("DeviceSchema {} exceeds the sensor budget of {} per root", schema.Id(), MAX_SENSORS_PER_ROOT);
    if(children)
    {
        for(const auto *child : *children)
        {
            const auto *component = find_child_device(schema, child->ComponentId()->string_view());
            if(!component)
                throw_error("ChildInstance '{}' references ComponentId '{}' that DeviceSchema {} does not define", child->InstanceId()->string_view(), child->ComponentId()->string_view(),
                    schema.Id());
            const size_t child_count = CountSensors(*schemas.at(component->SchemaId()), child->ChildInstances(), schemas);
            if(child_count > MAX_SENSORS_PER_ROOT - count)
                throw_error("DeviceSchema {} exceeds the sensor budget of {} per root", schema.Id(), MAX_SENSORS_PER_ROOT);
            count += child_count;
        }
    }
    return count;
}


void SchemaDatabaseP::AddSensors(Root &root, const nst::schemadb::v1::DeviceSchema &schema, uint32_t base, const std::string &path, const SpecSensors &specs)
{
    if(!schema.Sensors())
        return;
    for(const auto *definition : *schema.Sensors())
    {
        const int64_t sensor_id = int64_t{ base } + definition->IdOffset();
        if(sensor_id < std::numeric_limits<int32_t>::min() || sensor_id > std::numeric_limits<int32_t>::max())
            throw_error("sensor '{}' at instance path '{}' has sensor id {} beyond int32", definition->Name()->string_view(), path, sensor_id);
        auto sensor = specs.at(definition->SensorSpec());
        sensor.sensor_id = static_cast<int32_t>(sensor_id);
        root.sensors.push_back(Sensor{ path, sensor, definition });
    }
}


void SchemaDatabaseP::AddChildren(Root &root, const nst::schemadb::v1::DeviceSchema &schema, const ChildInstances *children, const std::string &path, const Schemas &schemas, const SpecSensors &specs)
{
    if(!children)
        return;
    std::set<std::string_view> ids;
    for(const auto *child : *children)
    {
        const auto id = child->InstanceId()->string_view();
        validate_instance_id(id);
        if(!ids.insert(id).second)
            throw_error("duplicate ChildInstance InstanceId '{}' at instance path '{}'", id, path);
        const auto *component = find_child_device(schema, child->ComponentId()->string_view());
        if(!component)
            throw_error("ChildInstance '{}' references ComponentId '{}' that DeviceSchema {} does not define", id, child->ComponentId()->string_view(), schema.Id());

        const auto &child_schema = *schemas.at(component->SchemaId());
        const auto child_path = path.empty() ? std::string(id) : fmt::format("{}/{}", path, id);
        AddSensors(root, child_schema, child->SensorIdBase(), child_path, specs);
        AddChildren(root, child_schema, child->ChildInstances(), child_path, schemas, specs);
    }
}


void SchemaDatabaseP::IndexSensors(Root &root)
{
    // Retired sensors keep their ids reserved, so they take part in the uniqueness check
    std::vector<int32_t> ids;
    for(const auto &sensor : root.sensors)
        ids.push_back(sensor.sensor.sensor_id);
    std::sort(ids.begin(), ids.end());
    if(const auto duplicate = std::adjacent_find(ids.begin(), ids.end()); duplicate != ids.end())
        throw_error("sensor id {} is used twice in DeviceSchema {}", *duplicate, root.schema->Id());

    for(uint32_t i = 0; i < root.sensors.size(); ++i)
    {
        if(root.sensors[i].definition->Status() == nst::schemadb::v1::SensorStatus_active)
            root.sensors_order.push_back(i);
    }
    std::sort(root.sensors_order.begin(), root.sensors_order.end(),
        [&root](uint32_t lhs, uint32_t rhs)
        {
            const auto &left = root.sensors[lhs];
            const auto &right = root.sensors[rhs];
            return std::make_tuple(std::string_view(left.path), left.definition->Name()->string_view()) < std::make_tuple(std::string_view(right.path), right.definition->Name()->string_view());
        });
}


const SchemaDatabaseP::Root *SchemaDatabaseP::FindRoot(const DeviceURN &urn) const
{
    if(urn.iana_id != _database->IanaId())
        return nullptr;
    const auto root = std::lower_bound(_roots.begin(), _roots.end(), urn.schema_id, [](const Root &entry, uint32_t schema_id) { return entry.packed_schema_id < schema_id; });
    return root != _roots.end() && root->packed_schema_id == urn.schema_id ? &*root : nullptr;
}


std::optional<SchemaSensor> SchemaDatabaseP::FindSensor(const DeviceURN &urn, std::string_view instance, std::string_view name) const
{
    const auto *root = FindRoot(urn);
    if(!root)
        return std::nullopt;
    const auto key = std::make_tuple(instance, name);
    const auto found = std::lower_bound(root->sensors_order.begin(), root->sensors_order.end(), key,
        [root](uint32_t index, const std::tuple<std::string_view, std::string_view> &value)
        {
            const auto &sensor = root->sensors[index];
            return std::make_tuple(std::string_view(sensor.path), sensor.definition->Name()->string_view()) < value;
        });
    if(found == root->sensors_order.end())
        return std::nullopt;
    const auto &sensor = root->sensors[*found];
    if(sensor.path != instance || sensor.definition->Name()->string_view() != name)
        return std::nullopt;
    return sensor.sensor;
}


std::optional<SchemaSensor> SchemaDatabaseP::FindSensor(uint32_t iana_id, uint32_t schema_id, std::string_view instance, std::string_view name) const
{
    if(schema_id > MAX_SCHEMA_ID)
        return std::nullopt;
    return FindSensor(make_device_urn(iana_id, schema_id, 0), instance, name);
}


std::string SchemaDatabaseP::GetSensorManifestJson(const std::vector<DeviceIdentity> &devices) const
{
    std::vector<DeviceURN> urns;
    urns.reserve(devices.size());
    for(const auto &device : devices)
        urns.push_back(make_device_urn(device.iana_id, device.schema_id, device.device_id));
    return ToJson(urns);
}


std::string SchemaDatabaseP::ToJson(const std::vector<DeviceURN> &devices) const
{
    std::string out = "{\"Revision\":";
    append_json_string(out, _database->Revision()->string_view());

    out += ",\"SensorTypes\":{";
    const char *separator = "";
    for(const auto *spec : *_database->SensorSpecs())
    {
        fmt::format_to(std::back_inserter(out), "{}\"{}\":{{\"unit\":", separator, spec->Id());
        append_json_string(out, spec->Unit()->string_view());
        out += ",\"dataType\":";
        append_json_string(out, spec->Type()->string_view());
        append_json_member(out, "description", spec->Description());
        if(spec->Metadata())
        {
            out += ",\"metadata\":{";
            const char *metadata_separator = "";
            for(const auto *entry : *spec->Metadata())
            {
                out += metadata_separator;
                append_json_string(out, entry->Key()->string_view());
                out += ':';
                append_json_string(out, entry->Value() ? entry->Value()->string_view() : std::string_view());
                metadata_separator = ",";
            }
            out += '}';
        }
        out += '}';
        separator = ",";
    }

    out += "},\"DeviceSchema\":{";
    separator = "";
    for(const auto *schema : *_database->DeviceSchemas())
    {
        fmt::format_to(std::back_inserter(out), "{}\"{}\":{{\"name\":", separator, schema->Id());
        append_json_string(out, schema->Name()->string_view());
        append_json_member(out, "version", schema->Version());
        append_json_member(out, "type", schema->Type());
        append_json_member(out, "manufacturer", schema->Manufacturer());
        append_json_member(out, "model", schema->Model());
        append_json_member(out, "hw_revision", schema->HWRevision());
        append_json_member(out, "description", schema->Description());
        if(schema->ChildDevices())
        {
            out += ",\"childDevices\":{";
            const char *child_separator = "";
            for(const auto *child : *schema->ChildDevices())
            {
                out += child_separator;
                append_json_string(out, child->Id()->string_view());
                fmt::format_to(std::back_inserter(out), ":\"{}\"", child->SchemaId());
                child_separator = ",";
            }
            out += '}';
        }
        out += '}';
        separator = ",";
    }

    out += "},\"Devices\":{";
    separator = "";
    std::vector<DeviceURN> listed;
    for(const auto &urn : devices)
    {
        const auto *root = FindRoot(urn);
        if(!root || std::find(listed.begin(), listed.end(), urn) != listed.end())
            continue;
        listed.push_back(urn);

        out += separator;
        out += '"';
        append_uuid(out, urn);
        fmt::format_to(std::back_inserter(out), "\":{{\"schemaId\":\"{}\"", root->schema->Id());
        if(root->instance)
        {
            out += ",\"instance\":";
            append_json_string(out, root->instance->Id()->string_view());
        }
        out += ",\"sensors\":[";
        const char *sensor_separator = "";
        for(const auto &sensor : root->sensors)
        {
            if(sensor.definition->Status() != nst::schemadb::v1::SensorStatus_active)
                continue;
            fmt::format_to(std::back_inserter(out), "{}{{\"sensorId\":{},\"sensorTypeId\":\"{}\"", sensor_separator, sensor.sensor.sensor_id, sensor.definition->SensorSpec());
            if(sensor.definition->PeriodMs() != 0)
                fmt::format_to(std::back_inserter(out), ",\"periodMs\":{}", sensor.definition->PeriodMs());
            out += ",\"name\":";
            append_json_string(out, sensor.definition->Name()->string_view());
            append_json_member(out, "description", sensor.definition->Description());
            out += ",\"path\":";
            append_json_string(out, sensor.path);
            out += '}';
            sensor_separator = ",";
        }
        out += "]}";
        separator = ",";
    }
    out += "}}";
    return out;
}

}
