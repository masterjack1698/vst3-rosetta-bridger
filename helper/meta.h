// Metadati del plugin originale, letti da Contents/Resources/bridge.meta
// (generato da "bridge-helper meta"). Formato a righe separate da tab.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct MetaClass
{
    std::string cidHex; // 32 caratteri esadecimali = i 16 byte del TUID
    std::string category;
    std::string name;
    int cardinality = 0;
    std::string vendor;
    std::string version;
    std::string sdkVersion;
    std::string subCategories;
    uint32_t classFlags = 0;
};

struct MetaBus
{
    std::string media; // "audio" | "event"
    std::string dir;   // "in" | "out"
    int index = 0;
    int channels = 0;
    std::string name;
    int busType = 0; // 0 = main, 1 = aux
    int flags = 0;
    uint64_t arrangement = 0;
};

struct MetaParam
{
    uint32_t id = 0;
    std::string title;
    std::string shortTitle;
    std::string units;
    int stepCount = 0;
    double defaultValue = 0.0;
    int unitId = 0;
    int flags = 0;
};

struct MetaMidi
{
    int channel = 0;
    int controller = 0;
    uint32_t paramId = 0;
};

struct Meta
{
    std::string factoryVendor, factoryUrl, factoryEmail;
    int factoryFlags = 0;
    std::vector<MetaClass> classes;
    std::string controllerCidHex;
    std::vector<MetaBus> buses;
    std::vector<MetaParam> params;
    std::vector<MetaMidi> midi;
    std::string sourceVst3Path;
};

bool loadMeta(const std::string& path, Meta& out, std::string& error);
