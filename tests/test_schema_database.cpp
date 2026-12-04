// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <v1/schema_db_generated.h>
#include <vector>
#include "nst_api.h"
#include "nst_c.h"

namespace schemadb = nst::schemadb::v1;

static constexpr uint32_t NVIDIA_IANA_ID = 5703;
static constexpr uint32_t HMC_SCHEMA_ID = 393473;
static constexpr uint32_t GPU_SCHEMA_ID = 65793;
static constexpr uint32_t GPU_SMA_SCHEMA_ID = 327937;
static constexpr uint32_t HPM_SMA_SCHEMA_ID = 328449;

namespace schema_database_test
{

struct SpecDef
{
    uint32_t id = 0;
    std::string unit;
    std::string type;
    std::string description;
    std::vector<std::pair<std::string, std::string>> metadata;
};

struct SensorDef
{
    int32_t offset = 0;
    uint32_t spec = 0;
    std::string name;
    uint32_t period_ms = 0;
    schemadb::SensorStatus status = schemadb::SensorStatus_active;
    std::string description;
};

struct ChildDeviceDef
{
    std::string id;
    uint32_t schema_id = 0;
};

struct SchemaDef
{
    uint32_t id = 0;
    std::string name;
    std::string type;
    std::string manufacturer;
    std::vector<ChildDeviceDef> children;
    std::vector<SensorDef> sensors;
};

struct ChildInstanceDef
{
    std::string id;
    std::string component;
    uint32_t base = 0;
    std::vector<ChildInstanceDef> children;
};

struct InstanceDef
{
    std::string id;
    uint32_t schema_id = 0;
    uint32_t base = 0;
    std::vector<ChildInstanceDef> children;
};

struct DatabaseDef
{
    uint32_t format_version = 1;
    uint32_t iana_id = NVIDIA_IANA_ID;
    std::string revision = "r1";
    std::vector<SpecDef> specs;
    std::vector<SchemaDef> schemas;
    std::vector<InstanceDef> instances;
};

// Removes the file when the test ends
struct TempFile
{
    std::string path;

    explicit TempFile(const std::vector<uint8_t> &bytes)
    {
        std::string pattern = "/tmp/nst-schema-db-XXXXXX";
        const int fd = mkstemp(pattern.data());
        if(fd < 0)
            throw std::runtime_error("mkstemp failed");
        close(fd);
        path = pattern;
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;
    ~TempFile()
    {
        unlink(path.c_str());
    }
};

}

using namespace schema_database_test;


static const char *nullable(const std::string &value)
{
    return value.empty() ? nullptr : value.c_str();
}


static std::vector<flatbuffers::Offset<schemadb::ChildInstance>> build_child_instances(flatbuffers::FlatBufferBuilder &builder, const std::vector<ChildInstanceDef> &children)
{
    std::vector<flatbuffers::Offset<schemadb::ChildInstance>> offsets;
    for(const auto &child : children)
    {
        const auto grandchildren = build_child_instances(builder, child.children);
        offsets.push_back(schemadb::CreateChildInstanceDirect(builder, child.id.c_str(), child.component.c_str(), child.base, grandchildren.empty() ? nullptr : &grandchildren));
    }
    return offsets;
}


static std::vector<uint8_t> build_database(const DatabaseDef &database)
{
    flatbuffers::FlatBufferBuilder builder;

    std::vector<flatbuffers::Offset<schemadb::SensorSpecEntry>> specs;
    for(const auto &spec : database.specs)
    {
        std::vector<flatbuffers::Offset<schemadb::MetadataEntry>> metadata;
        for(const auto &[key, value] : spec.metadata)
            metadata.push_back(schemadb::CreateMetadataEntryDirect(builder, key.c_str(), value.c_str()));
        specs.push_back(schemadb::CreateSensorSpecEntryDirect(builder, spec.id, spec.unit.c_str(), spec.type.c_str(), nullable(spec.description), metadata.empty() ? nullptr : &metadata));
    }

    std::vector<flatbuffers::Offset<schemadb::DeviceSchema>> schemas;
    for(const auto &schema : database.schemas)
    {
        std::vector<flatbuffers::Offset<schemadb::ChildDevice>> children;
        for(const auto &child : schema.children)
            children.push_back(schemadb::CreateChildDeviceDirect(builder, child.id.c_str(), child.schema_id));
        std::vector<flatbuffers::Offset<schemadb::SensorDefinition>> sensors;
        for(const auto &sensor : schema.sensors)
            sensors.push_back(schemadb::CreateSensorDefinitionDirect(builder, sensor.offset, sensor.spec, sensor.period_ms, sensor.name.c_str(), nullable(sensor.description), sensor.status));
        schemas.push_back(schemadb::CreateDeviceSchemaDirect(builder, schema.id, schema.name.c_str(), nullptr, nullable(schema.type), nullable(schema.manufacturer), nullptr, nullptr, nullptr,
            children.empty() ? nullptr : &children, sensors.empty() ? nullptr : &sensors));
    }

    std::vector<flatbuffers::Offset<schemadb::Instance>> instances;
    for(const auto &instance : database.instances)
    {
        const auto children = build_child_instances(builder, instance.children);
        instances.push_back(schemadb::CreateInstanceDirect(builder, instance.id.c_str(), instance.schema_id, instance.base, children.empty() ? nullptr : &children));
    }

    schemadb::FinishSchemaDatabaseBuffer(builder,
        schemadb::CreateSchemaDatabaseDirect(builder, database.format_version, database.iana_id, "test", database.revision.c_str(), &specs, &schemas, instances.empty() ? nullptr : &instances));
    return { builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize() };
}


static std::shared_ptr<const nst::SchemaDatabase> load(const DatabaseDef &database)
{
    const TempFile file(build_database(database));
    return nst::SchemaDatabase::Load(file.path);
}


// Shaped like libnst/schema_db/nvidia-5703.json, but kept here so that file's values can change
static DatabaseDef nvidia_database()
{
    DatabaseDef database;
    database.specs = {
        { 1, "pldm.DegreesC", "float32", "Temperature, degrees Celsius", { { "category", "temperature" } }                     },
        { 2, "pldm.Watts",    "float32", "Power draw, watts",            { { "category", "power" } }                           },
        { 3, "pldm.Joules",   "float32", "Cumulative energy, joules",    { { "category", "energy" }, { "monotonic", "true" } } },
    };
    database.schemas = {
        { HMC_SCHEMA_ID,     "HMC",     "HMC",     "NVIDIA", { { "GPU", GPU_SCHEMA_ID }, { "GPU_SMA", GPU_SMA_SCHEMA_ID }, { "HPM_SMA", HPM_SMA_SCHEMA_ID } },
         { { 0, 2, "total_gpu_power", 150, schemadb::SensorStatus_active, "" } }                                                                     },
        { GPU_SCHEMA_ID,     "GPU",     "GPU",     "NVIDIA", {},
         { { 0, 1, "temp", 150, schemadb::SensorStatus_active, "" }, { 1, 1, "tlimit_temp", 150, schemadb::SensorStatus_active, "" }, { 2, 2, "power", 150, schemadb::SensorStatus_active, "" },
                { 3, 2, "dram_power", 150, schemadb::SensorStatus_active, "" }, { 4, 3, "energy", 150, schemadb::SensorStatus_active, "" } }         },
        { GPU_SMA_SCHEMA_ID, "GPU_SMA", "GPU_SMA", "NVIDIA", {},
         { { 0, 1, "sma_temp", 150, schemadb::SensorStatus_active, "" }, { 1, 1, "hscc_temp", 150, schemadb::SensorStatus_active, "" }, { 2, 1, "hsc_temp", 150, schemadb::SensorStatus_active, "" },
                { 3, 2, "hsc_power", 150, schemadb::SensorStatus_active, "" }, { 4, 2, "hscc_power", 150, schemadb::SensorStatus_active, "" } }      },
        { HPM_SMA_SCHEMA_ID, "HPM_SMA", "HPM_SMA", "NVIDIA", {},
         { { 0, 1, "sma_temp", 150, schemadb::SensorStatus_active, "" }, { 1, 1, "external_sma_temp", 150, schemadb::SensorStatus_active, "" },
                { 2, 1, "gpu_vr_temp", 150, schemadb::SensorStatus_active, "" }, { 3, 1, "busbar_temp", 150, schemadb::SensorStatus_active, "" },
                { 4, 1, "cpu_die_temp", 150, schemadb::SensorStatus_active, "" }, { 5, 1, "cpu_soc_temp", 150, schemadb::SensorStatus_active, "" } } },
    };
    database.instances = {
        { "HMC_0", HMC_SCHEMA_ID, 0,
         { { "GPU_0", "GPU", 1000, {} }, { "GPU_1", "GPU", 2000, {} }, { "GPU_2", "GPU", 3000, {} }, { "GPU_3", "GPU", 4000, {} }, { "GPU_SMA_0", "GPU_SMA", 5000, {} },
                { "GPU_SMA_1", "GPU_SMA", 6000, {} }, { "GPU_SMA_2", "GPU_SMA", 7000, {} }, { "GPU_SMA_3", "GPU_SMA", 8000, {} }, { "HPM_SMA_0", "HPM_SMA", 9000, {} },
                { "HPM_SMA_1", "HPM_SMA", 10000, {} } } }
    };
    return database;
}


// Root schema 1 with child GPU (schema 2); also used standalone through schema 2
static DatabaseDef small_example()
{
    DatabaseDef database;
    database.specs = {
        { 1, "pldm.DegreesC", "float32", "Temp \"core\"\nC", { { "category", "temperature" } } },
        { 2, "pldm.Watts",    "uint16",  "",                 {}                                },
    };
    database.schemas = {
        { 1, "Node", "Node", "NVIDIA", { { "GPU", 2 } }, { { 0, 2, "total_power", 1000, schemadb::SensorStatus_active, "" } }                                                 },
        { 2, "GPU",  "",     "",       {},               { { 0, 1, "temp", 150, schemadb::SensorStatus_active, "" }, { 1, 1, "old", 0, schemadb::SensorStatus_retired, "" } } },
    };
    database.instances = {
        { "N_0", 1, 0, { { "GPU_0", "GPU", 1000, {} } } }
    };
    return database;
}


TEST_CASE("SchemaDatabase - every database built from schema_db loads", "[schema-db]")
{
    const auto executable_dir = std::filesystem::read_symlink("/proc/self/exe").parent_path();
    auto directory = executable_dir / NST_SCHEMA_DB_INSTALL_DIR;
    if(!std::filesystem::is_directory(directory))
        directory = NST_SCHEMA_DB_BINARY_DIR;
    size_t loaded = 0;
    for(const auto &entry : std::filesystem::directory_iterator(directory))
    {
        if(entry.path().extension() != ".bin")
            continue;
        CAPTURE(entry.path().string());
        CHECK_NOTHROW(nst::SchemaDatabase::Load(entry.path().string()));
        ++loaded;
    }
    CHECK(loaded > 0);
}


TEST_CASE("SchemaDatabase - resolves sensors of the NVIDIA database", "[schema-db]")
{
    const auto database = load(nvidia_database());

    const auto total = database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "", "total_gpu_power");
    REQUIRE(total);
    CHECK(total->sensor_id == 0);
    CHECK(total->precision == nst::Nst::Precision::FLOAT32);
    CHECK(std::get<nst::PLDMSensorUnits>(total->unit) == nst::PLDMSensorUnits::Watts);

    const auto temp = database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "GPU_1", "temp");
    REQUIRE(temp);
    CHECK(temp->sensor_id == 2000);
    CHECK(std::get<nst::PLDMSensorUnits>(temp->unit) == nst::PLDMSensorUnits::DegreesC);

    CHECK(database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "HPM_SMA_1", "busbar_temp")->sensor_id == 10003);
    CHECK(database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "GPU_SMA_3", "hscc_power")->sensor_id == 8004);
    CHECK(database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "GPU_3", "energy")->sensor_id == 4004);

    // A schema without a root instance is a device of its own with base 0
    CHECK(database->FindSensor(NVIDIA_IANA_ID, GPU_SCHEMA_ID, "", "temp")->sensor_id == 0);

    CHECK_FALSE(database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "GPU_9", "temp"));
    CHECK_FALSE(database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "GPU_1", "missing"));
    CHECK_FALSE(database->FindSensor(NVIDIA_IANA_ID, HMC_SCHEMA_ID, "", "temp"));
    CHECK_FALSE(database->FindSensor(NVIDIA_IANA_ID, 1234, "", "temp"));
    CHECK_FALSE(database->FindSensor(32473, HMC_SCHEMA_ID, "GPU_1", "temp"));
    CHECK_FALSE(database->FindSensor(NVIDIA_IANA_ID, 0x10000000, "GPU_1", "temp"));
}


TEST_CASE("SchemaDatabase - nested child instances, retired sensors and units", "[schema-db]")
{
    DatabaseDef definition;
    definition.specs = {
        { 1, "gpumgmt.LinearVelocity", "int16",   "", {} },
        { 2, "pldm.Volts",             "float64", "", {} },
        { 3, "pldm.Counts",            "int64",   "", {} },
        { 4, "pldm.Counts",            "uint64",  "", {} }
    };
    definition.schemas = {
        { 1, "Tray",  "", "", { { "Board", 2 } }, {}                                                                                                                                   },
        { 2, "Board", "", "", { { "Chip", 3 } },
         { { 1, 2, "rail", 0, schemadb::SensorStatus_active, "" }, { 2, 3, "events", 0, schemadb::SensorStatus_active, "" }, { 3, 4, "bytes", 0, schemadb::SensorStatus_active, "" } } },
        { 3, "Chip",  "", "", {},                 { { 5, 1, "temp", 0, schemadb::SensorStatus_active, "" }, { 6, 1, "legacy", 0, schemadb::SensorStatus_retired, "" } }                },
    };
    definition.instances = {
        { "T_0", 1, 0, { { "B_0", "Board", 100, { { "C_0", "Chip", 200, {} }, { "C_1", "Chip", 300, {} } } } } }
    };
    const auto database = load(definition);

    const auto rail = database->FindSensor(NVIDIA_IANA_ID, 1, "B_0", "rail");
    REQUIRE(rail);
    CHECK(rail->sensor_id == 101);
    CHECK(rail->precision == nst::Nst::Precision::FLOAT64);
    CHECK(std::get<nst::PLDMSensorUnits>(rail->unit) == nst::PLDMSensorUnits::Volts);

    const auto events = database->FindSensor(NVIDIA_IANA_ID, 1, "B_0", "events");
    REQUIRE(events);
    CHECK(events->precision == nst::Nst::Precision::INT64);
    const auto bytes = database->FindSensor(NVIDIA_IANA_ID, 1, "B_0", "bytes");
    REQUIRE(bytes);
    CHECK(bytes->precision == nst::Nst::Precision::UINT64);

    const auto temp = database->FindSensor(NVIDIA_IANA_ID, 1, "B_0/C_1", "temp");
    REQUIRE(temp);
    CHECK(temp->sensor_id == 305);
    CHECK(temp->precision == nst::Nst::Precision::INT16);
    CHECK(std::get<nst::GPUMgmtUnits>(temp->unit) == nst::GPUMgmtUnits::LinearVelocity);

    CHECK_FALSE(database->FindSensor(NVIDIA_IANA_ID, 1, "B_0/C_1", "legacy"));
    CHECK_FALSE(database->FindSensor(NVIDIA_IANA_ID, 1, "C_1", "temp"));
}


TEST_CASE("SchemaDatabase - signed sensor IDs", "[schema-db]")
{
    for(const auto offset : { 0, -1, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max() })
    {
        CAPTURE(offset);
        DatabaseDef definition;
        definition.specs = {
            { 1, "pldm.DegreesC", "float32", "", {} }
        };
        definition.schemas = {
            { 1, "Device", "", "", {}, { { offset, 1, "temp", 0, schemadb::SensorStatus_active, "" } } }
        };
        const auto standalone = load(definition);
        const auto sensor = standalone->FindSensor(NVIDIA_IANA_ID, 1, "", "temp");
        REQUIRE(sensor);
        CHECK(sensor->sensor_id == offset);
        CHECK_THAT(standalone->GetSensorManifestJson({
                       { NVIDIA_IANA_ID, 1, 1 }
        }),
            Catch::Matchers::ContainsSubstring("\"sensorId\":" + std::to_string(offset) + ","));

        // A nonzero unsigned base can still produce a valid signed ID.
        if(offset < 0)
        {
            definition.instances = {
                { "D_0", 1, static_cast<uint32_t>(int64_t{ std::numeric_limits<int32_t>::max() } - offset), {} }
            };
            const auto translated = load(definition)->FindSensor(NVIDIA_IANA_ID, 1, "", "temp");
            REQUIRE(translated);
            CHECK(translated->sensor_id == std::numeric_limits<int32_t>::max());
        }
    }
}


TEST_CASE("SchemaDatabase - invalid files are rejected", "[schema-db][errors]")
{
    CHECK_THROWS_WITH(nst::SchemaDatabase::Load("/nonexistent/nst.schema-db.bin"), Catch::Matchers::ContainsSubstring("cannot open"));

    {
        const TempFile garbage(std::vector<uint8_t>{ 'n', 'o', 't', ' ', 'a', ' ', 'd', 'b' });
        CHECK_THROWS_WITH(nst::SchemaDatabase::Load(garbage.path), Catch::Matchers::ContainsSubstring("not a valid"));
    }
    {
        auto bytes = build_database(small_example());
        bytes[4] = 'X'; // file identifier
        const TempFile wrong_identifier(bytes);
        CHECK_THROWS_WITH(nst::SchemaDatabase::Load(wrong_identifier.path), Catch::Matchers::ContainsSubstring("not a valid"));
    }

    const std::vector<std::pair<std::string, std::function<void(DatabaseDef &)>>> cases = {
        { "FormatVersion",                                  [](DatabaseDef &d) { d.format_version = 2; }                                                    },
        { "duplicate SensorSpec",                           [](DatabaseDef &d) { d.specs[1].id = 1; }                                                       },
        { "unknown sensor Unit 'pldm.Bogus'",               [](DatabaseDef &d) { d.specs[0].unit = "pldm.Bogus"; }                                          },
        { "unknown sensor Unit 'kelvin'",                   [](DatabaseDef &d) { d.specs[0].unit = "kelvin"; }                                              },
        { "unknown sensor Type",                            [](DatabaseDef &d) { d.specs[0].type = "float16"; }                                             },
        { "exceeds 28 bits",                                [](DatabaseDef &d) { d.schemas[1].id = 0x10000000; }                                            },
        { "duplicate DeviceSchema",                         [](DatabaseDef &d) { d.schemas[1].id = 1; }                                                     },
        { "neither Sensors nor ChildDevices",               [](DatabaseDef &d) { d.schemas.push_back({ 7, "Empty", "", "", {}, {} }); }                     },
        { "duplicate sensor Name",                          [](DatabaseDef &d) { d.schemas[1].sensors[1].name = "temp"; }                                   },
        { "unknown sensor Status",                          [](DatabaseDef &d) { d.schemas[1].sensors[0].status = static_cast<schemadb::SensorStatus>(2); } },
        { "unknown SensorSpec",                             [](DatabaseDef &d) { d.schemas[1].sensors[0].spec = 9; }                                        },
        { "duplicate ChildDevice",                          [](DatabaseDef &d) { d.schemas[0].children.push_back({ "GPU", 2 }); }                           },
        { "references unknown DeviceSchema 9",              [](DatabaseDef &d) { d.schemas[0].children[0].schema_id = 9; }                                  },
        { "duplicate Instance Id",                          [](DatabaseDef &d) { d.instances.push_back({ "N_0", 2, 0, {} }); }                              },
        { "second root instance",                           [](DatabaseDef &d) { d.instances.push_back({ "N_1", 1, 5000, {} }); }                           },
        { "Instance 'N_1' references unknown DeviceSchema", [](DatabaseDef &d) { d.instances.push_back({ "N_1", 8, 0, {} }); }                              },
        { "must not contain '/'",                           [](DatabaseDef &d) { d.instances[0].children[0].id = "GPU/0"; }                                 },
        { "duplicate ChildInstance",                        [](DatabaseDef &d) { d.instances[0].children.push_back({ "GPU_0", "GPU", 2000, {} }); }         },
        { "does not define",                                [](DatabaseDef &d) { d.instances[0].children[0].component = "CPU"; }                            },
        // GPU_1's temp (1000 + 0) lands on GPU_0's temp
        { "sensor id 1000 is used twice",                   [](DatabaseDef &d) { d.instances[0].children.push_back({ "GPU_1", "GPU", 1000, {} }); }         },
        // Retired offsets stay reserved: GPU_1's temp (1001) lands on GPU_0's retired "old"
        { "sensor id 1001 is used twice",                   [](DatabaseDef &d) { d.instances[0].children.push_back({ "GPU_1", "GPU", 1001, {} }); }         },
        { "beyond int32",                                   [](DatabaseDef &d) { d.instances[0].children[0].base = 0x7FFFFFFF; }                            },
    };
    for(const auto &[message, mutate] : cases)
    {
        CAPTURE(message);
        auto definition = small_example();
        mutate(definition);
        CHECK_THROWS_WITH(load(definition), Catch::Matchers::ContainsSubstring(message));
    }
}


TEST_CASE("SchemaDatabase - rejects excessive sensor expansion before indexing", "[schema-db][errors]")
{
    auto definition = small_example();
    definition.schemas[1].sensors.clear();
    for(int32_t i = 0; i < 1000; ++i)
        definition.schemas[1].sensors.push_back({ i, 1, "sensor_" + std::to_string(i), 0, schemadb::SensorStatus_active, "" });
    definition.instances[0].children.clear();
    for(uint32_t i = 0; i < 1000; ++i)
        definition.instances[0].children.push_back({ "GPU_" + std::to_string(i), "GPU", 1 + i * 1000, {} });
    CHECK_THROWS_WITH(load(definition), Catch::Matchers::ContainsSubstring("sensor budget of 1000000 per root"));
}


TEST_CASE("SchemaDatabase - sensor descriptions are preserved and escaped", "[schema-db][json]")
{
    auto definition = small_example();
    definition.schemas[1].sensors[0].description = "GPU \"core\"\ntemperature";
    const auto json = load(definition)
                          ->GetSensorManifestJson({
                              { NVIDIA_IANA_ID, 1, 1 }
    });
    CHECK_THAT(json, Catch::Matchers::ContainsSubstring(R"("name":"temp","description":"GPU \"core\"\u000atemperature","path":"GPU_0")"));
}


TEST_CASE("SchemaDatabase - sensor manifest JSON", "[schema-db][json]")
{
    const auto database = load(small_example());

    // 5703 = 0x1647; each URN is its little-endian wire bytes, so schema 1 packs to 0x00800001 and device 0x1234 to 0x48B4
    const std::string node =
        R"("47160000-0100-8000-b448-000000000000":{"schemaId":"1","instance":"N_0","sensors":[)" R"({"sensorId":0,"sensorTypeId":"2","periodMs":1000,"name":"total_power","path":""},)" R"({"sensorId":1000,"sensorTypeId":"1","periodMs":150,"name":"temp","path":"GPU_0"}]})";
    const std::string gpu = R"("47160000-0200-8000-8500-000000000000":{"schemaId":"2","sensors":[)" R"({"sensorId":0,"sensorTypeId":"1","periodMs":150,"name":"temp","path":""}]})";
    const std::string prefix =
        R"({"Revision":"r1","SensorTypes":{)" R"("1":{"unit":"pldm.DegreesC","dataType":"float32","description":"Temp \"core\"\u000aC",)" R"("metadata":{"category":"temperature"}},)" R"("2":{"unit":"pldm.Watts","dataType":"uint16"}},)" R"("DeviceSchema":{"1":{"name":"Node","type":"Node","manufacturer":"NVIDIA","childDevices":{"GPU":"2"}},)" R"("2":{"name":"GPU"}},"Devices":{)";

    // Repeated and unknown devices are skipped
    const auto json = database->GetSensorManifestJson({
        { NVIDIA_IANA_ID, 1,  0x1234 },
        { NVIDIA_IANA_ID, 77, 1      },
        { NVIDIA_IANA_ID, 1,  0x1234 },
        { NVIDIA_IANA_ID, 2,  5      }
    });
    CHECK(json == prefix + node + "," + gpu + "}}");
    CHECK(database->GetSensorManifestJson({}) == prefix + "}}");
    CHECK_THROWS(database->GetSensorManifestJson({
        { NVIDIA_IANA_ID, 1, 0xC000000000000000ULL }
    }));
}

TEST_CASE("Nst - schema database lookups and manifest", "[schema-db][nst]")
{
    auto nst = nst::Nst::Create();
    auto *hmc = nst->AddDevice(NVIDIA_IANA_ID, HMC_SCHEMA_ID, 0x1234);
    auto *gpu = nst->AddDevice(NVIDIA_IANA_ID, GPU_SCHEMA_ID, 0x99);
    nst->AddDevice(32473, 1, 1);

    CHECK_FALSE(hmc->FindSensor("GPU_1", "temp"));
    CHECK(nst->GetSensorManifestJson().empty());

    const auto database = load(nvidia_database());
    nst->SetSchemaDatabase(database);
    CHECK(hmc->FindSensor("GPU_1", "temp")->sensor_id == 2000);
    CHECK(hmc->FindSensor("", "total_gpu_power")->sensor_id == 0);
    CHECK(gpu->FindSensor("", "temp")->sensor_id == 0);
    CHECK(nst->GetSensorManifestJson()
          == database->GetSensorManifestJson({
              { NVIDIA_IANA_ID, HMC_SCHEMA_ID, 0x1234 },
              { NVIDIA_IANA_ID, GPU_SCHEMA_ID, 0x99   }
    }));

    // One loaded database serves several Nst instances
    auto other = nst::Nst::Create();
    other->SetSchemaDatabase(database);
    CHECK(other->AddDevice(NVIDIA_IANA_ID, HMC_SCHEMA_ID, 0x5678)->FindSensor("HPM_SMA_0", "cpu_die_temp")->sensor_id == 9004);

    struct ForeignDatabase final : nst::SchemaDatabase
    {
        std::optional<nst::SchemaSensor> FindSensor(uint32_t, uint32_t, std::string_view, std::string_view) const override
        {
            return std::nullopt;
        }
        std::string GetSensorManifestJson(const std::vector<nst::DeviceIdentity> &) const override
        {
            return {};
        }
    };
    CHECK_THROWS_WITH(nst->SetSchemaDatabase(std::make_shared<ForeignDatabase>()), Catch::Matchers::ContainsSubstring("SchemaDatabase::Load"));
    CHECK(hmc->FindSensor("GPU_1", "temp"));

    nst->SetSchemaDatabase(nullptr);
    CHECK_FALSE(hmc->FindSensor("GPU_1", "temp"));
    CHECK(nst->GetSensorManifestJson().empty());
}


TEST_CASE("C wrapper API - schema database", "[c-api][wrapper][schema-db]")
{
    nst_schema_database_t *database = nullptr;
    CHECK(nst_schema_database_load("/nonexistent/nst.schema-db.bin", &database) == NST_STATUS_RUNTIME_ERROR);
    CHECK(database == nullptr);
    CHECK(nst_schema_database_load(nullptr, &database) == NST_STATUS_INVALID_ARGUMENT);
    {
        const TempFile file(build_database(nvidia_database()));
        REQUIRE(nst_schema_database_load(file.path.c_str(), &database) == NST_STATUS_OK);
    }
    REQUIRE(database != nullptr);

    bool found = false;
    nst_schema_sensor_t sensor{};
    REQUIRE(nst_schema_database_find_sensor(database, NVIDIA_IANA_ID, HMC_SCHEMA_ID, "GPU_1", "power", &found, &sensor) == NST_STATUS_OK);
    CHECK(found);
    CHECK(sensor.sensor_id == 2002);
    CHECK(sensor.precision == NST_PRECISION_FLOAT32);
    CHECK(sensor.unit.kind == NST_SENSOR_UNIT_PLDM);
    CHECK(sensor.unit.value.pldm == NST_PLDM_SENSOR_UNIT_WATTS);
    REQUIRE(nst_schema_database_find_sensor(database, NVIDIA_IANA_ID, HMC_SCHEMA_ID, "GPU_1", "missing", &found, &sensor) == NST_STATUS_OK);
    CHECK_FALSE(found);
    CHECK(nst_schema_database_find_sensor(database, NVIDIA_IANA_ID, HMC_SCHEMA_ID, nullptr, "power", &found, &sensor) == NST_STATUS_INVALID_ARGUMENT);

    const nst_device_identity_t devices[] = {
        { NVIDIA_IANA_ID, HMC_SCHEMA_ID, 0x1234 }
    };
    size_t required = 0;
    CHECK(nst_schema_database_get_sensor_manifest_json(database, devices, 1, nullptr, 0, &required) == NST_STATUS_BUFFER_TOO_SMALL);
    std::string json(required, '\0');
    REQUIRE(nst_schema_database_get_sensor_manifest_json(database, devices, 1, json.data(), json.size(), &required) == NST_STATUS_OK);
    json.resize(required - 1);
    CHECK_THAT(json, Catch::Matchers::ContainsSubstring("\"instance\":\"HMC_0\""));
    CHECK(nst_schema_database_get_sensor_manifest_json(database, nullptr, 1, nullptr, 0, &required) == NST_STATUS_INVALID_ARGUMENT);

    nst_t *nst = nullptr;
    REQUIRE(nst_create(&nst) == NST_STATUS_OK);
    nst_device_t *hmc = nullptr;
    REQUIRE(nst_add_device(nst, NVIDIA_IANA_ID, HMC_SCHEMA_ID, 0x1234, &hmc) == NST_STATUS_OK);
    REQUIRE(nst_device_find_sensor(hmc, "GPU_1", "power", &found, &sensor) == NST_STATUS_OK);
    CHECK_FALSE(found);
    REQUIRE(nst_get_sensor_manifest_json(nst, nullptr, 0, &required) == NST_STATUS_BUFFER_TOO_SMALL);
    CHECK(required == 1);

    // The Nst instance keeps the database alive after its handle is destroyed
    REQUIRE(nst_set_schema_database(nst, database) == NST_STATUS_OK);
    nst_schema_database_destroy(database);
    REQUIRE(nst_device_find_sensor(hmc, "HPM_SMA_1", "busbar_temp", &found, &sensor) == NST_STATUS_OK);
    CHECK(found);
    CHECK(sensor.sensor_id == 10003);
    REQUIRE(nst_get_sensor_manifest_json(nst, nullptr, 0, &required) == NST_STATUS_BUFFER_TOO_SMALL);
    std::string nst_json(required, '\0');
    REQUIRE(nst_get_sensor_manifest_json(nst, nst_json.data(), nst_json.size(), &required) == NST_STATUS_OK);
    CHECK(nst_json.substr(0, required - 1) == json);

    REQUIRE(nst_set_schema_database(nst, nullptr) == NST_STATUS_OK);
    REQUIRE(nst_device_find_sensor(hmc, "HPM_SMA_1", "busbar_temp", &found, &sensor) == NST_STATUS_OK);
    CHECK_FALSE(found);
    CHECK(nst_set_schema_database(nullptr, nullptr) == NST_STATUS_INVALID_ARGUMENT);
    nst_schema_database_destroy(nullptr);
    nst_destroy(nst);
}
