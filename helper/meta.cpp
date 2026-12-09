#include "meta.h"

#include <cstdlib>
#include <fstream>

namespace {

std::vector<std::string> split(const std::string& line)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : line)
    {
        if (c == '\t')
        {
            out.push_back(cur);
            cur.clear();
        }
        else if (c != '\r')
            cur += c;
    }
    out.push_back(cur);
    return out;
}

int toInt(const std::string& s) { return std::atoi(s.c_str()); }
uint32_t toU32(const std::string& s) { return static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); }

} // namespace

bool loadMeta(const std::string& path, Meta& m, std::string& error)
{
    std::ifstream in(path);
    if (!in)
    {
        error = "impossibile aprire " + path;
        return false;
    }

    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty())
            continue;
        const auto f = split(line);
        const std::string& k = f[0];

        if (k == "factory" && f.size() >= 5)
        {
            m.factoryVendor = f[1];
            m.factoryUrl = f[2];
            m.factoryEmail = f[3];
            m.factoryFlags = toInt(f[4]);
        }
        else if (k == "class" && f.size() >= 10)
        {
            MetaClass c;
            c.cidHex = f[1];
            c.category = f[2];
            c.name = f[3];
            c.cardinality = toInt(f[4]);
            c.vendor = f[5];
            c.version = f[6];
            c.sdkVersion = f[7];
            c.subCategories = f[8];
            c.classFlags = toU32(f[9]);
            m.classes.push_back(c);
        }
        else if (k == "controller_cid" && f.size() >= 2)
        {
            m.controllerCidHex = f[1];
        }
        else if (k == "bus" && f.size() >= 9)
        {
            MetaBus b;
            b.media = f[1];
            b.dir = f[2];
            b.index = toInt(f[3]);
            b.channels = toInt(f[4]);
            b.name = f[5];
            b.busType = toInt(f[6]);
            b.flags = toInt(f[7]);
            b.arrangement = std::strtoull(f[8].c_str(), nullptr, 10);
            m.buses.push_back(b);
        }
        else if (k == "param" && f.size() >= 9)
        {
            MetaParam p;
            p.id = toU32(f[1]);
            p.title = f[2];
            p.shortTitle = f[3];
            p.units = f[4];
            p.stepCount = toInt(f[5]);
            p.defaultValue = std::strtod(f[6].c_str(), nullptr);
            p.unitId = toInt(f[7]);
            p.flags = toInt(f[8]);
            m.params.push_back(p);
        }
        else if (k == "midi" && f.size() >= 4)
        {
            MetaMidi mm;
            mm.channel = toInt(f[1]);
            mm.controller = toInt(f[2]);
            mm.paramId = toU32(f[3]);
            m.midi.push_back(mm);
        }
        else if (k == "source" && f.size() >= 2)
        {
            m.sourceVst3Path = f[1];
        }
    }

    if (m.classes.empty())
    {
        error = "nessuna classe in " + path;
        return false;
    }
    return true;
}
