// Wrapper arm64: un plugin VST3 che si presenta alla DAW con la stessa identità
// del plugin x86_64 originale, letta da Contents/Resources/bridge.meta (relinking).
//
// Il wrapper:
//   - espone gli stessi CID, nomi, bus e parametri dell'originale;
//   - accetta lo stato salvato nel progetto, lo conserva byte per byte e lo restituisce;
//   - inoltra audio, eventi e parametri al processo helper x86_64 tramite shared memory
//     (vedi HelperClient::processBlock e bridge_ipc.h);
//   - apre la GUI reale nella finestra fluttuante gestita dall'helper.
// Ogni evento importante finisce in /tmp/vst3-bridge.log.

#include "HelperClient.h"
#include "meta.h"
#include "bridge_ipc.h"

#include "public.sdk/source/vst/vstaudioeffect.h"
#include "public.sdk/source/vst/vsteditcontroller.h"

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"

#include <CoreFoundation/CoreFoundation.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

// ---------------------------------------------------------------------------------
// utilità
// ---------------------------------------------------------------------------------
void logf(const char* fmt, ...)
{
    // File aperto una volta sola in append: evita open/close a ogni riga di log.
    // La modalità append garantisce che le scritture dei due processi (wrapper
    // e helper) non si sovrascrivano a livello di sistema operativo.
    static FILE* f = std::fopen("/tmp/vst3-bridge.log", "a");
    if (!f)
        return;
    std::fprintf(f, "[pid %d] ", static_cast<int>(getpid()));
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fflush(f); // flush esplicito: i log sono diagnostica e non vanno persi
}

void copyStr(char* dst, size_t cap, const std::string& s)
{
    std::strncpy(dst, s.c_str(), cap - 1);
    dst[cap - 1] = 0;
}

// UTF-8 -> UTF-16 (TChar / char16)
template <typename T>
void toWide(const std::string& s, T* dst, size_t cap)
{
    size_t n = 0;
    size_t i = 0;
    while (i < s.size() && n + 1 < cap)
    {
        uint32_t c = static_cast<unsigned char>(s[i++]);
        auto cont = [&](size_t k) -> uint32_t {
            return i + k < s.size() ? (static_cast<unsigned char>(s[i + k]) & 0x3F) : 0;
        };
        if (c >= 0xF0)
        {
            c = ((c & 0x07) << 18) | (cont(0) << 12) | (cont(1) << 6) | cont(2);
            i += 3;
        }
        else if (c >= 0xE0)
        {
            c = ((c & 0x0F) << 12) | (cont(0) << 6) | cont(1);
            i += 2;
        }
        else if (c >= 0xC0)
        {
            c = ((c & 0x1F) << 6) | cont(0);
            i += 1;
        }
        if (c >= 0x10000)
        {
            if (n + 2 >= cap)
                break;
            c -= 0x10000;
            dst[n++] = static_cast<T>(0xD800 + (c >> 10));
            dst[n++] = static_cast<T>(0xDC00 + (c & 0x3FF));
        }
        else
            dst[n++] = static_cast<T>(c);
    }
    dst[n] = 0;
}

bool hexToBytes(const std::string& hex, uint8_t out[16])
{
    if (hex.size() != 32)
        return false;
    for (int i = 0; i < 16; ++i)
    {
        unsigned v = 0;
        if (std::sscanf(hex.c_str() + i * 2, "%2x", &v) != 1)
            return false;
        out[i] = static_cast<uint8_t>(v);
    }
    return true;
}

std::string resolveHelperExecutable()
{
    Dl_info info {};
    if (dladdr(reinterpret_cast<void*>(&resolveHelperExecutable), &info) && info.dli_fname)
    {
        std::string p = info.dli_fname;
        for (int i = 0; i < 4; ++i)
        {
            const auto cut = p.rfind('/');
            if (cut == std::string::npos)
                break;
            p = p.substr(0, cut);
        }
        const std::string candidate = p + "/build/bridge-helper";
        if (::access(candidate.c_str(), X_OK) == 0)
            return candidate;
    }
    return "/usr/local/bin/bridge-helper";
}

// ---------------------------------------------------------------------------------
// utilità condivise
// ---------------------------------------------------------------------------------
// Somma i canali audio dei bus del plugin. Unico punto di definizione: usato sia
// da getOrCreateSharedClient sia dal costruttore di BridgeComponent.
void countAudioChannels(const Meta& m, int32_t& inCh, int32_t& outCh)
{
    inCh = 0;
    outCh = 0;
    for (const auto& b : m.buses)
    {
        if (b.media == "audio")
        {
            if (b.dir == "in")
                inCh += b.channels;
            else if (b.dir == "out")
                outCh += b.channels;
        }
    }
}

// ---------------------------------------------------------------------------------
// condivisione HelperClient tra BridgeComponent e BridgeController per stesso plugin
// ---------------------------------------------------------------------------------
std::shared_ptr<HelperClient> getOrCreateSharedClient(const Meta& m, const std::string& helperPath)
{
    static std::mutex regMtx;
    static std::map<std::string, std::weak_ptr<HelperClient>> registry;

    int32_t inCh = 0;
    int32_t outCh = 0;
    countAudioChannels(m, inCh, outCh);

    const std::string key = m.sourceVst3Path + "|" + helperPath;
    std::lock_guard<std::mutex> lk(regMtx);
    auto it = registry.find(key);
    if (it != registry.end())
    {
        if (auto existing = it->second.lock())
            return existing;
    }

    auto created = std::make_shared<HelperClient>(helperPath, m.sourceVst3Path, inCh, outCh);
    registry[key] = created;
    return created;
}

// ---------------------------------------------------------------------------------
// vista stub arm64: espone IPlugView ad Ableton e apre la GUI reale nella finestra
// fluttuante gestita dal processo helper x86_64.
// ---------------------------------------------------------------------------------
class BridgeView : public IPlugView
{
public:
    BridgeView(std::shared_ptr<HelperClient> clientPtr, std::string title)
        : client_(std::move(clientPtr))
        , title_(std::move(title))
        , refCount_(1)
    {
    }

    ~BridgeView()
    {
        if (attached_)
            removed();
    }

    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        QUERY_INTERFACE(_iid, obj, FUnknown::iid, FUnknown)
        QUERY_INTERFACE(_iid, obj, IPlugView::iid, IPlugView)
        *obj = nullptr;
        return kNoInterface;
    }

    uint32 PLUGIN_API addRef() SMTG_OVERRIDE
    {
        return ++refCount_;
    }

    uint32 PLUGIN_API release() SMTG_OVERRIDE
    {
        const uint32 r = --refCount_;
        if (r == 0)
            delete this;
        return r;
    }

    tresult PLUGIN_API isPlatformTypeSupported(FIDString type) SMTG_OVERRIDE
    {
        if (type && std::strcmp(type, kPlatformTypeNSView) == 0)
            return kResultTrue;
        return kResultFalse;
    }

    tresult PLUGIN_API attached(void* /*parent*/, FIDString type) SMTG_OVERRIDE
    {
        if (!type || std::strcmp(type, kPlatformTypeNSView) != 0)
            return kResultFalse;

        attached_ = true;
        int32_t w = width_;
        int32_t h = height_;
        bool resizable = false;

        if (client_ && client_->guiOpen(w, h, title_.c_str(), w, h, resizable))
        {
            if (w > 0)
                width_ = w;
            if (h > 0)
                height_ = h;
            canResize_ = resizable;
            logf("BridgeView::attached -> finestra helper aperta (%dx%d, resizable=%d)",
                 width_, height_, canResize_ ? 1 : 0);

            if (frame_)
            {
                ViewRect r(0, 0, width_, height_);
                frame_->resizeView(this, &r);
            }

        }
        else
        {
            // guiOpen ha messo la richiesta in coda (helper non pronto).
            // attached_ resta true: quando il worker aprirà la finestra,
            // removed() la chiuderà solo se l'utente ha chiuso l'editor.
            logf("BridgeView::attached -> guiOpen rinviato (helper non ancora pronto)");
        }
        return kResultOk;
    }

    tresult PLUGIN_API removed() SMTG_OVERRIDE
    {
        if (attached_)
        {
            attached_ = false;
            if (client_)
                client_->guiClose();
            logf("BridgeView::removed -> finestra helper chiusa");
        }
        return kResultOk;
    }

    tresult PLUGIN_API onWheel(float /*distance*/) SMTG_OVERRIDE
    {
        return kResultFalse;
    }

    tresult PLUGIN_API onKeyDown(char16 /*key*/, int16 /*keyCode*/, int16 /*modifiers*/) SMTG_OVERRIDE
    {
        return kResultFalse;
    }

    tresult PLUGIN_API onKeyUp(char16 /*key*/, int16 /*keyCode*/, int16 /*modifiers*/) SMTG_OVERRIDE
    {
        return kResultFalse;
    }

    tresult PLUGIN_API getSize(ViewRect* size) SMTG_OVERRIDE
    {
        if (!size)
            return kInvalidArgument;
        *size = ViewRect(0, 0, width_, height_);
        return kResultOk;
    }

    tresult PLUGIN_API onSize(ViewRect* newSize) SMTG_OVERRIDE
    {
        if (!newSize)
            return kInvalidArgument;

        const int32_t reqW = newSize->getWidth();
        const int32_t reqH = newSize->getHeight();
        if (reqW <= 0 || reqH <= 0)
            return kInvalidArgument;

        int32_t outW = reqW;
        int32_t outH = reqH;
        if (attached_ && client_)
        {
            client_->guiResize(reqW, reqH, outW, outH);
        }
        if (outW > 0)
            width_ = outW;
        if (outH > 0)
            height_ = outH;
        *newSize = ViewRect(0, 0, width_, height_);
        return kResultOk;
    }

    tresult PLUGIN_API onFocus(TBool /*state*/) SMTG_OVERRIDE
    {
        return kResultOk;
    }

    tresult PLUGIN_API setFrame(IPlugFrame* frame) SMTG_OVERRIDE
    {
        frame_ = frame;
        return kResultOk;
    }

    tresult PLUGIN_API canResize() SMTG_OVERRIDE
    {
        return canResize_ ? kResultTrue : kResultFalse;
    }

    tresult PLUGIN_API checkSizeConstraint(ViewRect* rect) SMTG_OVERRIDE
    {
        if (!rect)
            return kInvalidArgument;
        if (!canResize_)
            *rect = ViewRect(0, 0, width_, height_);
        return kResultOk;
    }

private:
    std::shared_ptr<HelperClient> client_;
    std::string title_;
    IPlugFrame* frame_ = nullptr;
    int32_t width_ = 640;
    int32_t height_ = 420;
    bool canResize_ = false;
    bool attached_ = false;
    uint32 refCount_ = 1;
};

// ---------------------------------------------------------------------------------
// componente (processore): espone gli stessi bus del plugin originale, salva/ripristina
// lo stato e inoltra audio, eventi e parametri al processo helper x86_64
// ---------------------------------------------------------------------------------
class BridgeComponent : public Steinberg::Vst::AudioEffect
{
public:
    explicit BridgeComponent(std::shared_ptr<const Meta> m) : meta(std::move(m))
    {
        int32_t inCh = 0;
        int32_t outCh = 0;
        countAudioChannels(*meta, inCh, outCh);
        pluginInChannels = inCh;
        pluginOutChannels = outCh;

        const std::string helperPath = resolveHelperExecutable();
        client = getOrCreateSharedClient(*meta, helperPath);
        evBuf.reserve(512);
        prmBuf.reserve(4096);
        logf("componente creato (client=%p, inCh=%d, outCh=%d, helper=%s, source=%s)",
             static_cast<void*>(client.get()), inCh, outCh, helperPath.c_str(),
             meta->sourceVst3Path.c_str());
    }

    ~BridgeComponent() SMTG_OVERRIDE
    {
        if (client)
            client->shutdown();
        logf("componente distrutto");
    }

    tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE
    {
        tresult r = Steinberg::Vst::AudioEffect::initialize(context);
        if (r != kResultOk)
            return r;

        for (const auto& b : meta->buses)
        {
            TChar name[128];
            toWide(b.name, name, 128);
            const BusType type = b.busType == 0 ? kMain : kAux;
            if (b.media == "audio")
            {
                if (b.dir == "in")
                    addAudioInput(name, b.arrangement, type, b.flags);
                else
                    addAudioOutput(name, b.arrangement, type, b.flags);
            }
            else
            {
                if (b.dir == "in")
                    addEventInput(name, b.channels, type, b.flags);
                else
                    addEventOutput(name, b.channels, type, b.flags);
            }
        }
        logf("componente inizializzato (%zu bus)", meta->buses.size());
        return kResultOk;
    }

    tresult PLUGIN_API terminate() SMTG_OVERRIDE
    {
        if (client)
            client->shutdown();
        return Steinberg::Vst::AudioEffect::terminate();
    }

    tresult PLUGIN_API setupProcessing(ProcessSetup& setup) SMTG_OVERRIDE
    {
        tresult r = Steinberg::Vst::AudioEffect::setupProcessing(setup);
        if (client && setup.maxSamplesPerBlock > 0)
        {
            // Non blocca: l'helper parte (o si riattiva) in un thread di controllo.
            // Finché non è pronto, process() scrive silenzio.
            const double sr = setup.sampleRate > 0.0 ? setup.sampleRate : 48000.0;
            client->startAsync(sr, setup.maxSamplesPerBlock);
            logf("setupProcessing(sr=%.1f, block=%d) -> avvio helper richiesto", sr,
                 static_cast<int>(setup.maxSamplesPerBlock));
        }
        return r;
    }

    tresult PLUGIN_API getControllerClassId(TUID classID) SMTG_OVERRIDE
    {
        uint8_t id[16];
        if (!hexToBytes(meta->controllerCidHex, id))
            return kResultFalse;
        std::memcpy(classID, id, 16);
        return kResultTrue;
    }

    tresult PLUGIN_API setState(IBStream* state) SMTG_OVERRIDE
    {
        blob.clear();
        if (!state)
            return kResultFalse;

        uint8_t buf[4096];
        for (;;)
        {
            int32 got = 0;
            if (state->read(buf, sizeof buf, &got) != kResultOk || got <= 0)
                break;
            blob.insert(blob.end(), buf, buf + got);
        }

        if (client)
            client->setState(blob);

        logf("setState: ricevuti %zu byte", blob.size());
        return kResultOk;
    }

    tresult PLUGIN_API getState(IBStream* state) SMTG_OVERRIDE
    {
        if (!state)
            return kResultFalse;

        if (client)
        {
            std::vector<uint8_t> remoteBlob;
            if (client->getState(remoteBlob) && !remoteBlob.empty())
                blob = std::move(remoteBlob);
        }

        if (!blob.empty())
        {
            int32 written = 0;
            state->write(blob.data(), static_cast<int32>(blob.size()), &written);
        }

        logf("getState: restituiti %zu byte", blob.size());
        return kResultOk;
    }

    tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE
    {
        if (data.numSamples <= 0)
        {
            writeSilence(data);
            return kResultOk;
        }

        // Thread audio: niente avvii, niente attese. Se l'helper non è pronto (o è occupato)
        // questo blocco è silenzio.
        if (client && client->isReady())
        {
            collectEvents(data.inputEvents, evBuf);
            collectParams(data.inputParameterChanges, prmBuf);

            uint64_t silenceFlags = 0;
            if (client->processBlock(data, evBuf, prmBuf, silenceFlags))
            {
                if (data.numOutputs > 0 && data.outputs)
                {
                    data.outputs[0].silenceFlags = silenceFlags;
                    if (pluginOutChannels == 1)
                    {
                        for (int32 b = 0; b < data.numOutputs; ++b)
                        {
                            AudioBusBuffers& ob = data.outputs[b];
                            if (ob.numChannels >= 2 && ob.channelBuffers32 && ob.channelBuffers32[0])
                            {
                                for (int32 c = 1; c < ob.numChannels; ++c)
                                {
                                    if (ob.channelBuffers32[c])
                                    {
                                        std::memcpy(ob.channelBuffers32[c],
                                                    ob.channelBuffers32[0],
                                                    sizeof(float) * static_cast<size_t>(data.numSamples));
                                    }
                                }
                            }
                        }
                    }
                }
                return kResultOk;
            }
        }

        writeSilence(data);
        return kResultOk;
    }

private:
    static void collectEvents(IEventList* inputEvents, std::vector<bridge_ipc::ProcessEvent>& out)
    {
        out.clear();
        if (!inputEvents)
            return;

        const int32 count = inputEvents->getEventCount();
        for (int32 i = 0; i < count; ++i)
        {
            Event e {};
            if (inputEvents->getEvent(i, e) != kResultOk)
                continue;

            bridge_ipc::ProcessEvent pe {};
            pe.busIndex = e.busIndex;
            pe.sampleOffset = e.sampleOffset;

            if (e.type == Event::kNoteOnEvent)
            {
                pe.type = 1;
                pe.channel = e.noteOn.channel;
                pe.pitch = e.noteOn.pitch;
                pe.velocity = e.noteOn.velocity;
                pe.tuning = e.noteOn.tuning;
                pe.noteId = e.noteOn.noteId;
                out.push_back(pe);
            }
            else if (e.type == Event::kNoteOffEvent)
            {
                pe.type = 2;
                pe.channel = e.noteOff.channel;
                pe.pitch = e.noteOff.pitch;
                pe.velocity = e.noteOff.velocity;
                pe.tuning = e.noteOff.tuning;
                pe.noteId = e.noteOff.noteId;
                out.push_back(pe);
            }
        }
    }

    static void collectParams(IParameterChanges* inputChanges, std::vector<bridge_ipc::ProcessParam>& out)
    {
        out.clear();
        if (!inputChanges)
            return;

        const int32 qCount = inputChanges->getParameterCount();
        for (int32 i = 0; i < qCount; ++i)
        {
            IParamValueQueue* q = inputChanges->getParameterData(i);
            if (!q)
                continue;

            const ParamID pid = q->getParameterId();
            const int32 pts = q->getPointCount();
            for (int32 j = 0; j < pts; ++j)
            {
                int32 offset = 0;
                ParamValue val = 0.0;
                if (q->getPoint(j, offset, val) == kResultOk)
                {
                    bridge_ipc::ProcessParam pp {};
                    pp.paramId = pid;
                    pp.sampleOffset = offset;
                    pp.valueNormalized = val;
                    out.push_back(pp);
                }
            }
        }
    }

    static void writeSilence(ProcessData& data)
    {
        for (int32 b = 0; b < data.numOutputs; ++b)
        {
            AudioBusBuffers& ob = data.outputs[b];
            for (int32 c = 0; c < ob.numChannels; ++c)
                if (ob.channelBuffers32 && ob.channelBuffers32[c])
                    std::memset(ob.channelBuffers32[c], 0, sizeof(float) * static_cast<size_t>(data.numSamples));
            ob.silenceFlags = (ob.numChannels >= 64) ? ~0ULL : ((1ULL << ob.numChannels) - 1);
        }
    }

    std::shared_ptr<const Meta> meta;
    std::shared_ptr<HelperClient> client;
    int32_t pluginInChannels = 0;
    int32_t pluginOutChannels = 0;
    std::vector<uint8_t> blob;
    std::vector<bridge_ipc::ProcessEvent> evBuf;
    std::vector<bridge_ipc::ProcessParam> prmBuf;
};

// ---------------------------------------------------------------------------------
// controller: stessi parametri (ID, nomi, flag) e stessa mappatura MIDI dell'originale
// ---------------------------------------------------------------------------------
class BridgeController : public EditController, public IMidiMapping
{
public:
    explicit BridgeController(std::shared_ptr<const Meta> m, std::shared_ptr<HelperClient> clientPtr)
        : meta(std::move(m))
        , sharedClient(std::move(clientPtr))
    {
        for (const auto& mm : meta->midi)
            midiMap[{mm.channel, mm.controller}] = mm.paramId;
        logf("controller creato");
    }

    tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE
    {
        tresult r = EditController::initialize(context);
        if (r != kResultOk)
            return r;

        for (const auto& p : meta->params)
        {
            ParameterInfo pi {};
            pi.id = p.id;
            toWide(p.title, pi.title, 128);
            toWide(p.shortTitle, pi.shortTitle, 128);
            toWide(p.units, pi.units, 128);
            pi.stepCount = p.stepCount;
            pi.defaultNormalizedValue = p.defaultValue;
            pi.unitId = p.unitId;
            pi.flags = p.flags;
            parameters.addParameter(pi);
        }
        logf("controller inizializzato (%zu parametri)", meta->params.size());
        return kResultOk;
    }

    IPlugView* PLUGIN_API createView(FIDString name) SMTG_OVERRIDE
    {
        if (!name || std::strcmp(name, ViewType::kEditor) != 0)
            return nullptr;

        std::string title = "MODO BASS (Bridge)";
        if (meta && !meta->classes.empty())
            title = meta->classes.front().name + " (Bridge)";

            logf("BridgeController::createView('%s') (client=%p, ready=%d)",
             name, static_cast<void*>(sharedClient.get()),
             (sharedClient && sharedClient->isReady()) ? 1 : 0);
        return new BridgeView(sharedClient, std::move(title));
    }

    tresult PLUGIN_API setComponentState(IBStream*) SMTG_OVERRIDE { return kResultOk; }

    // IMidiMapping
    tresult PLUGIN_API getMidiControllerAssignment(int32 /*busIndex*/, int16 channel, CtrlNumber number,
                                                   ParamID& id) SMTG_OVERRIDE
    {
        auto it = midiMap.find({static_cast<int>(channel), static_cast<int>(number)});
        if (it == midiMap.end())
            return kResultFalse;
        id = it->second;
        return kResultTrue;
    }

    OBJ_METHODS(BridgeController, EditController)
    DEFINE_INTERFACES
        DEF_INTERFACE(IMidiMapping)
    END_DEFINE_INTERFACES(EditController)
    REFCOUNT_METHODS(EditController)

private:
    std::shared_ptr<const Meta> meta;
    std::shared_ptr<HelperClient> sharedClient;
    std::map<std::pair<int, int>, ParamID> midiMap;
};

// ---------------------------------------------------------------------------------
// factory dinamica: classi e informazioni vengono da bridge.meta
// ---------------------------------------------------------------------------------
class BridgeFactory : public IPluginFactory3
{
public:
    explicit BridgeFactory(std::shared_ptr<const Meta> m) : meta(std::move(m)) {}

    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE
    {
        QUERY_INTERFACE(_iid, obj, FUnknown::iid, FUnknown)
        QUERY_INTERFACE(_iid, obj, IPluginFactory::iid, IPluginFactory)
        QUERY_INTERFACE(_iid, obj, IPluginFactory2::iid, IPluginFactory2)
        QUERY_INTERFACE(_iid, obj, IPluginFactory3::iid, IPluginFactory3)
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 PLUGIN_API addRef() SMTG_OVERRIDE { return ++refCount; }
    uint32 PLUGIN_API release() SMTG_OVERRIDE
    {
        const uint32 r = --refCount;
        if (r == 0)
            delete this;
        return r;
    }

    tresult PLUGIN_API getFactoryInfo(PFactoryInfo* info) SMTG_OVERRIDE
    {
        copyStr(info->vendor, sizeof info->vendor, meta->factoryVendor);
        copyStr(info->url, sizeof info->url, meta->factoryUrl);
        copyStr(info->email, sizeof info->email, meta->factoryEmail);
        info->flags = meta->factoryFlags;
        return kResultOk;
    }

    int32 PLUGIN_API countClasses() SMTG_OVERRIDE { return static_cast<int32>(meta->classes.size()); }

    tresult PLUGIN_API getClassInfo(int32 index, PClassInfo* info) SMTG_OVERRIDE
    {
        const MetaClass* c = at(index);
        if (!c)
            return kInvalidArgument;
        uint8_t id[16];
        hexToBytes(c->cidHex, id);
        std::memcpy(info->cid, id, 16);
        info->cardinality = c->cardinality;
        copyStr(info->category, sizeof info->category, c->category);
        copyStr(info->name, sizeof info->name, c->name);
        return kResultOk;
    }

    tresult PLUGIN_API getClassInfo2(int32 index, PClassInfo2* info) SMTG_OVERRIDE
    {
        const MetaClass* c = at(index);
        if (!c)
            return kInvalidArgument;
        uint8_t id[16];
        hexToBytes(c->cidHex, id);
        std::memcpy(info->cid, id, 16);
        info->cardinality = c->cardinality;
        copyStr(info->category, sizeof info->category, c->category);
        copyStr(info->name, sizeof info->name, c->name);
        info->classFlags = c->classFlags;
        copyStr(info->subCategories, sizeof info->subCategories, c->subCategories);
        copyStr(info->vendor, sizeof info->vendor, c->vendor);
        copyStr(info->version, sizeof info->version, c->version);
        copyStr(info->sdkVersion, sizeof info->sdkVersion, c->sdkVersion);
        return kResultOk;
    }

    tresult PLUGIN_API getClassInfoUnicode(int32 index, PClassInfoW* info) SMTG_OVERRIDE
    {
        const MetaClass* c = at(index);
        if (!c)
            return kInvalidArgument;
        uint8_t id[16];
        hexToBytes(c->cidHex, id);
        std::memcpy(info->cid, id, 16);
        info->cardinality = c->cardinality;
        copyStr(info->category, sizeof info->category, c->category);
        toWide(c->name, info->name, 64);
        info->classFlags = c->classFlags;
        copyStr(info->subCategories, sizeof info->subCategories, c->subCategories);
        toWide(c->vendor, info->vendor, 64);
        toWide(c->version, info->version, 64);
        toWide(c->sdkVersion, info->sdkVersion, 64);
        return kResultOk;
    }

    tresult PLUGIN_API setHostContext(FUnknown* /*context*/) SMTG_OVERRIDE { return kResultOk; }

    tresult PLUGIN_API createInstance(FIDString cid, FIDString iid, void** obj) SMTG_OVERRIDE
    {
        for (const auto& c : meta->classes)
        {
            uint8_t id[16];
            if (!hexToBytes(c.cidHex, id) || std::memcmp(cid, id, 16) != 0)
                continue;

            FUnknown* instance = nullptr;
            const std::string helperPath = resolveHelperExecutable();
            auto sharedClient = getOrCreateSharedClient(*meta, helperPath);
            if (c.category == "Audio Module Class")
                instance = static_cast<IAudioProcessor*>(new BridgeComponent(meta));
            else if (c.category == "Component Controller Class")
                instance = static_cast<IEditController*>(new BridgeController(meta, sharedClient));
            if (!instance)
                break;

            const tresult r = instance->queryInterface(iid, obj);
            instance->release();
            logf("createInstance(%s) -> %d", c.category.c_str(), static_cast<int>(r));
            return r;
        }
        *obj = nullptr;
        return kNoInterface;
    }

private:
    const MetaClass* at(int32 index) const
    {
        if (index < 0 || static_cast<size_t>(index) >= meta->classes.size())
            return nullptr;
        return &meta->classes[static_cast<size_t>(index)];
    }

    std::shared_ptr<const Meta> meta;
    std::atomic<uint32> refCount {1};
};

// bridge.meta sta in <bundle>/Contents/Resources; ricaviamo il percorso dal binario stesso.
std::shared_ptr<const Meta> loadOwnMeta()
{
    Dl_info info {};
    if (!dladdr(reinterpret_cast<void*>(&loadOwnMeta), &info) || !info.dli_fname)
    {
        logf("dladdr fallita");
        return nullptr;
    }
    std::string p = info.dli_fname; // .../Nome.vst3/Contents/MacOS/Nome
    for (int i = 0; i < 2; ++i)
    {
        const auto cut = p.rfind('/');
        if (cut == std::string::npos)
            return nullptr;
        p = p.substr(0, cut);
    }
    p += "/Resources/bridge.meta";

    auto meta = std::make_shared<Meta>();
    std::string error;
    if (!loadMeta(p, *meta, error))
    {
        logf("bridge.meta non caricato: %s", error.c_str());
        return nullptr;
    }
    logf("bridge.meta caricato: %zu classi, %zu bus, %zu parametri, %zu mappature MIDI", meta->classes.size(),
         meta->buses.size(), meta->params.size(), meta->midi.size());
    return meta;
}

} // namespace

// ---------------------------------------------------------------------------------
// punti d'ingresso del modulo VST3 (macOS)
// ---------------------------------------------------------------------------------
#define VST3_EXPORT __attribute__((visibility("default")))

extern "C" {

VST3_EXPORT bool bundleEntry(CFBundleRef)
{
    return true;
}

VST3_EXPORT bool bundleExit(void)
{
    return true;
}

VST3_EXPORT IPluginFactory* PLUGIN_API GetPluginFactory()
{
    static std::shared_ptr<const Meta> meta = loadOwnMeta();
    if (!meta)
        return nullptr;
    logf("GetPluginFactory");
    return new BridgeFactory(meta);
}

} // extern "C"