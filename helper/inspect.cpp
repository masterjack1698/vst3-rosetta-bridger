// bridge-helper, passo 2: istanzia il plugin (processore + controller, connessi tra loro
// da PlugProvider) e stampa in JSON bus, capacità del processore e parametri.
//
// Uso:  bridge-helper inspect /percorso/Plugin.vst3

#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstnoteexpression.h"
#include "pluginterfaces/vst/ivstunits.h"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

std::string jsonEscape(const std::string& s)
{
    std::string out;
    for (unsigned char c : s)
    {
        switch (c)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                }
                else
                    out += static_cast<char>(c);
        }
    }
    return out;
}

// String128 (UTF-16, terminata da 0) -> UTF-8
template <typename T>
std::string toUtf8(const T* s)
{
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

// Su macOS il TUID è l1..l4 in big-endian: stessi interi di Uid/Fields.0..3 in Ableton.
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

bool supports(FUnknown* obj, const FUID& iid)
{
    if (!obj)
        return false;
    void* p = nullptr;
    if (obj->queryInterface(iid, &p) == kResultOk && p)
    {
        static_cast<FUnknown*>(p)->release();
        return true;
    }
    return false;
}

const char* mediaName(MediaType m) { return m == kAudio ? "audio" : "event"; }
const char* dirName(BusDirection d) { return d == kInput ? "in" : "out"; }

} // namespace

int inspect(const char* path)
{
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

    // Cerchiamo la classe "Audio Module Class": è quella che Ableton salva nel progetto.
    VST3::Hosting::ClassInfo audioClass;
    bool found = false;
    for (const auto& ci : factory.classInfos())
    {
        if (ci.category() == "Audio Module Class")
        {
            audioClass = ci;
            found = true;
            break;
        }
    }
    if (!found)
    {
        std::fprintf(stderr, "nessuna Audio Module Class nella factory\n");
        return 4;
    }

    int result = 0;
    {
        IPtr<PlugProvider> provider = owned(new PlugProvider(factory, audioClass));
        if (!provider->initialize())
        {
            std::fprintf(stderr, "PlugProvider::initialize fallita (licenza? vedi messaggi sopra)\n");
            PluginContextFactory::instance().setPluginContext(nullptr);
            return 5;
        }

        IPtr<IComponent> component = provider->getComponentPtr();
        IPtr<IEditController> controller = provider->getControllerPtr();

        std::printf("{\n  \"bundle\": \"%s\",\n", jsonEscape(path).c_str());
        std::printf("  \"class_name\": \"%s\",\n", jsonEscape(audioClass.name()).c_str());
        std::printf("  \"class_cid\": \"%s\",\n", cidHex(audioClass.ID().data()).c_str());

        TUID controllerCid {};
        if (component && component->getControllerClassId(controllerCid) == kResultTrue)
            std::printf("  \"controller_class_cid\": \"%s\",\n", cidHex(controllerCid).c_str());
        else
            std::printf("  \"controller_class_cid\": null,\n");

        // --- bus ---------------------------------------------------------------
        IAudioProcessor* processor = nullptr;
        if (component)
            component->queryInterface(IAudioProcessor::iid, reinterpret_cast<void**>(&processor));

        std::printf("  \"buses\": [");
        bool first = true;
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
                    std::printf("%s\n    {\"media\": \"%s\", \"dir\": \"%s\", \"index\": %d, \"channels\": %d, "
                                "\"name\": \"%s\", \"bus_type\": \"%s\", \"default_active\": %s",
                                first ? "" : ",", mediaName(media), dirName(dir), static_cast<int>(i),
                                static_cast<int>(info.channelCount), jsonEscape(toUtf8(info.name)).c_str(),
                                info.busType == BusTypes::kMain ? "main" : "aux",
                                (info.flags & BusInfo::kDefaultActive) ? "true" : "false");
                    first = false;
                    if (media == kAudio && processor)
                    {
                        SpeakerArrangement arr = 0;
                        if (processor->getBusArrangement(dir, i, arr) == kResultTrue)
                            std::printf(", \"speaker_arrangement\": %llu", static_cast<unsigned long long>(arr));
                    }
                    std::printf("}");
                }
            }
        }
        std::printf("\n  ],\n");

        // --- processore --------------------------------------------------------
        if (processor)
        {
            std::printf("  \"processor\": {\"latency_samples\": %u, \"tail_samples\": %u, "
                        "\"supports_32bit\": %s, \"supports_64bit\": %s},\n",
                        static_cast<unsigned>(processor->getLatencySamples()),
                        static_cast<unsigned>(processor->getTailSamples()),
                        processor->canProcessSampleSize(kSample32) == kResultTrue ? "true" : "false",
                        processor->canProcessSampleSize(kSample64) == kResultTrue ? "true" : "false");
            processor->release();
        }
        else
            std::printf("  \"processor\": null,\n");

        // --- controller e parametri -------------------------------------------
        FUnknown* ctrlUnknown = controller ? static_cast<FUnknown*>(controller.operator->()) : nullptr;
        std::printf("  \"controller\": {\"present\": %s, \"has_midi_mapping\": %s, "
                    "\"has_note_expression\": %s, \"has_unit_info\": %s},\n",
                    controller ? "true" : "false",
                    supports(ctrlUnknown, IMidiMapping::iid) ? "true" : "false",
                    supports(ctrlUnknown, INoteExpressionController::iid) ? "true" : "false",
                    supports(ctrlUnknown, IUnitInfo::iid) ? "true" : "false");

        const int32 paramCount = controller ? controller->getParameterCount() : 0;
        std::printf("  \"parameter_count\": %d,\n  \"parameters\": [", static_cast<int>(paramCount));
        first = true;
        for (int32 i = 0; i < paramCount; ++i)
        {
            ParameterInfo pi {};
            if (controller->getParameterInfo(i, pi) != kResultTrue)
                continue;
            std::printf("%s\n    {\"id\": %u, \"title\": \"%s\", \"short_title\": \"%s\", \"units\": \"%s\", "
                        "\"step_count\": %d, \"default\": %.9g, \"unit_id\": %d, \"flags\": %d}",
                        first ? "" : ",", static_cast<unsigned>(pi.id), jsonEscape(toUtf8(pi.title)).c_str(),
                        jsonEscape(toUtf8(pi.shortTitle)).c_str(), jsonEscape(toUtf8(pi.units)).c_str(),
                        static_cast<int>(pi.stepCount), pi.defaultNormalizedValue, static_cast<int>(pi.unitId),
                        static_cast<int>(pi.flags));
            first = false;
        }
        std::printf("\n  ],\n");

        // --- tabella IMidiMapping: [canale, numero controller, id parametro] ---------
        // 130 = 128 CC + aftertouch + pitch bend (kCountCtrlNumber)
        std::printf("  \"midi_mapping\": [");
        IMidiMapping* midiMapping = nullptr;
        if (controller)
            controller->queryInterface(IMidiMapping::iid, reinterpret_cast<void**>(&midiMapping));
        if (midiMapping)
        {
            first = true;
            for (int16 ch = 0; ch < 16; ++ch)
            {
                for (int16 cc = 0; cc < 130; ++cc)
                {
                    ParamID id = 0;
                    if (midiMapping->getMidiControllerAssignment(0, ch, cc, id) == kResultTrue)
                    {
                        std::printf("%s%s[%d,%d,%u]", first ? "\n    " : ",", (!first && cc == 0) ? "\n    " : "",
                                    static_cast<int>(ch), static_cast<int>(cc), static_cast<unsigned>(id));
                        first = false;
                    }
                }
            }
            midiMapping->release();
        }
        std::printf("\n  ]\n}\n");
        std::fflush(stdout);
        // Qui provider, component e controller escono di scope: PlugProvider termina il plugin
        // prima che il Module (dichiarato prima) scarichi il bundle.
    }

    PluginContextFactory::instance().setPluginContext(nullptr);
    return result;
}
