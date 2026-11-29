// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <v1/schema_db_generated.h>
#include <vector>
#include "nst_api.h"
#include "private/device_urn.h"

namespace nst
{

class SchemaDatabaseP final : public SchemaDatabase
{
public:
    static std::shared_ptr<const SchemaDatabaseP> Load(const std::string &path);
    static std::shared_ptr<const SchemaDatabaseP> Parse(std::vector<uint8_t> buffer);

    std::optional<SchemaSensor> FindSensor(uint32_t iana_id, uint32_t schema_id, std::string_view instance, std::string_view name) const override;
    std::string GetSensorManifestJson(const std::vector<DeviceIdentity> &devices) const override;

    std::optional<SchemaSensor> FindSensor(const DeviceURN &urn, std::string_view instance, std::string_view name) const;
    std::string ToJson(const std::vector<DeviceURN> &devices) const;

private:
    struct Sensor
    {
        std::string path;
        SchemaSensor sensor;
        const nst::schemadb::v1::SensorDefinition *definition;
    };

    // A device the database describes: a root instance, or a schema without one
    struct Root
    {
        uint32_t packed_schema_id;
        const nst::schemadb::v1::DeviceSchema *schema;
        const nst::schemadb::v1::Instance *instance;
        std::vector<Sensor> sensors;         // instance tree order, for JSON
        std::vector<uint32_t> sensors_order; // indexes into sensors sorted by (path, name), for lookup
    };

    using SpecSensors = std::map<uint32_t, SchemaSensor>;
    using Schemas = std::map<uint32_t, const nst::schemadb::v1::DeviceSchema *>;
    using ChildInstances = flatbuffers::Vector<flatbuffers::Offset<nst::schemadb::v1::ChildInstance>>;

    explicit SchemaDatabaseP(std::vector<uint8_t> buffer);
    static size_t CountSensors(const nst::schemadb::v1::DeviceSchema &schema, const ChildInstances *children, const Schemas &schemas);
    static void AddSensors(Root &root, const nst::schemadb::v1::DeviceSchema &schema, uint32_t base, const std::string &path, const SpecSensors &specs);
    static void AddChildren(Root &root, const nst::schemadb::v1::DeviceSchema &schema, const ChildInstances *children, const std::string &path, const Schemas &schemas, const SpecSensors &specs);
    static void IndexSensors(Root &root);
    const Root *FindRoot(const DeviceURN &urn) const;

    std::vector<uint8_t> _buffer;
    const nst::schemadb::v1::SchemaDatabase *_database;
    std::vector<Root> _roots; // sorted by packed_schema_id
};

}
