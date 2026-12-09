// helper/dump_meta.cpp
#include "meta.h"

#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

// Pulisce \t, \r e \n così non rompono il formato TSV letto da loadMeta
std::string sanitizeTab(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s)
    {
        if (c == '\t' || c == '\n' || c == '\r')
            out += ' ';
        else
            out += c;
    }
    return out;
}

template <size_t N>
std::string sanitizeTab(const char (&a)[N])
{
    return sanitizeTab(std::string(a, strnlen(a, N)));
}

std::string sanitizeTab(const std::vector<std::string>& items)
{
    std::string out;
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (i > 0)
            out += "|";
        out += sanitizeTab(items[i]);
    }
    return out;
}

template <typename T>
std::string toUtf8(const T* s)
{
    if (!s)
        return {};
    std::string out;
    for (; *s; ++s)
    {
        uint32_t c = static_cast<uint16_t>(*s);
        if (c >= 0xD800 && c < 0xDC00 && s[1])
        {
            uint32_t lo = static_cast<uint16_t>(s[1]);
            if (lo >= 0xDC00 && lo < 0xE000)
            {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                ++s;
            }
        }
        if (c < 0x80)
            out += static_cast<char>(c);
        else if (c < 0x800)
        {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else if (c < 0x10000)
        {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else
        {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

void tuidToFields(const char* tuid, uint32_t out[4])
{
    for (int i = 0; i < 4; ++i)
    {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(tuid) + i * 4;
        out[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    }
}

std::string cidHex(const char* tuid)
{
    uint32_t f[4];
    tuidToFields(tuid, f);
    char buf[40];
    std::snprintf(buf, sizeof buf, "%08X%08X%08X%08X", f[0], f[1], f[2], f[3]);
    return buf;
}

} // namespace

int dumpMeta(const char* path)
{
    char resolved[PATH_MAX];
    const std::string absSource =
        (path && ::realpath(path, resolved)) ? std::string(resolved) : std::string(path ? path : "");
    std::printf("source\t%s\n", sanitizeTab(absSource).c_str());

    PlugProvider::setErrorStream(&std::cerr);

    std::string error;
    auto module = VST3::Hosting::Module::create(path, error);
    if (!module)
    {
        std::fprintf(stderr, "Module::create fallita: %s\n", error.c_str());
        return 3;
    }

    HostApplication* hostRaw = new HostApplication();
    IPtr<HostApplication> hostApp = owned(hostRaw);
    PluginContextFactory::instance().setPluginContext(hostRaw);

    const auto& factory = module->getFactory();
    factory.setHostContext(hostRaw);

    PFactoryInfo finfo {};
    if (factory.get() && factory.get()->getFactoryInfo(&finfo) == kResultOk)
    {
        std::printf("factory\t%s\t%s\t%s\t%d\n",
                    sanitizeTab(finfo.vendor).c_str(),
                    sanitizeTab(finfo.url).c_str(),
                    sanitizeTab(finfo.email).c_str(),
                    static_cast<int>(finfo.flags));
    }

    VST3::Hosting::ClassInfo audioClass;
    bool foundAudio = false;

    for (const auto& ci : factory.classInfos())
    {
        if (!foundAudio && ci.category() == "Audio Module Class")
        {
            audioClass = ci;
            foundAudio = true;
        }
        std::printf("class\t%s\t%s\t%s\t%d\t%s\t%s\t%s\t%s\t%u\n",
                    cidHex(ci.ID().data()).c_str(),
                    sanitizeTab(ci.category()).c_str(),
                    sanitizeTab(ci.name()).c_str(),
                    static_cast<int>(ci.cardinality()),
                    sanitizeTab(ci.vendor()).c_str(),
                    sanitizeTab(ci.version()).c_str(),
                    sanitizeTab(ci.sdkVersion()).c_str(),
                    sanitizeTab(ci.subCategories()).c_str(),
                    static_cast<unsigned>(ci.classFlags()));
    }

    if (!foundAudio)
    {
        std::fprintf(stderr, "nessuna Audio Module Class nella factory\n");
        PluginContextFactory::instance().setPluginContext(nullptr);
        return 4;
    }

    {
        IPtr<PlugProvider> provider = owned(new PlugProvider(factory, audioClass));
        if (!provider->initialize())
        {
            std::fprintf(stderr, "PlugProvider::initialize fallita\n");
            PluginContextFactory::instance().setPluginContext(nullptr);
            return 5;
        }

        IPtr<IComponent> component = provider->getComponentPtr();
        IPtr<IEditController> controller = provider->getControllerPtr();

        TUID controllerCid {};
        if (component && component->getControllerClassId(controllerCid) == kResultTrue)
            std::printf("controller_cid\t%s\n", cidHex(controllerCid).c_str());

        IAudioProcessor* processor = nullptr;
        if (component)
            component->queryInterface(IAudioProcessor::iid, reinterpret_cast<void**>(&processor));

        for (MediaType media : {static_cast<MediaType>(kAudio), static_cast<MediaType>(kEvent)})
        {
            for (BusDirection dir : {static_cast<BusDirection>(kInput), static_cast<BusDirection>(kOutput)})
            {
                const int32 n = component ? component->getBusCount(media, dir) : 0;
                for (int32 i = 0; i < n; ++i)
                {
                    BusInfo info {};
                    if (component->getBusInfo(media, dir, i, info) != kResultTrue)
                        continue;

                    SpeakerArrangement arr = 0;
                    if (media == kAudio && processor)
                        processor->getBusArrangement(dir, i, arr);

                    std::printf("bus\t%s\t%s\t%d\t%d\t%s\t%d\t%d\t%llu\n",
                                media == kAudio ? "audio" : "event",
                                dir == kInput ? "in" : "out",
                                static_cast<int>(i),
                                static_cast<int>(info.channelCount),
                                sanitizeTab(toUtf8(info.name)).c_str(),
                                info.busType == BusTypes::kMain ? 0 : 1,
                                static_cast<int>(info.flags),
                                static_cast<unsigned long long>(arr));
                }
            }
        }

        if (processor)
            processor->release();

        const int32 paramCount = controller ? controller->getParameterCount() : 0;
        for (int32 i = 0; i < paramCount; ++i)
        {
            ParameterInfo pi {};
            if (controller->getParameterInfo(i, pi) != kResultTrue)
                continue;
            std::printf("param\t%u\t%s\t%s\t%s\t%d\t%.9g\t%d\t%d\n",
                        static_cast<unsigned>(pi.id),
                        sanitizeTab(toUtf8(pi.title)).c_str(),
                        sanitizeTab(toUtf8(pi.shortTitle)).c_str(),
                        sanitizeTab(toUtf8(pi.units)).c_str(),
                        static_cast<int>(pi.stepCount),
                        pi.defaultNormalizedValue,
                        static_cast<int>(pi.unitId),
                        static_cast<int>(pi.flags));
        }

        IMidiMapping* midiMapping = nullptr;
        if (controller)
            controller->queryInterface(IMidiMapping::iid, reinterpret_cast<void**>(&midiMapping));
        if (midiMapping)
        {
            for (int16 ch = 0; ch < 16; ++ch)
            {
                for (int16 cc = 0; cc < 130; ++cc)
                {
                    ParamID id = 0;
                    if (midiMapping->getMidiControllerAssignment(0, ch, cc, id) == kResultTrue)
                    {
                        std::printf("midi\t%d\t%d\t%u\n",
                                    static_cast<int>(ch),
                                    static_cast<int>(cc),
                                    static_cast<unsigned>(id));
                    }
                }
            }
            midiMapping->release();
        }
    }

    PluginContextFactory::instance().setPluginContext(nullptr);
    return 0;
}