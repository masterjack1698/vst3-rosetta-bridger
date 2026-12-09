// bridge-helper, passo 3: render offline.
// Istanzia il plugin, manda una nota MIDI, elabora l'audio a blocchi e scrive un WAV.
// Serve a verificare che il plugin suoni davvero (licenza compresa) e a provare
// il ciclo di process che il wrapper dovrà più avanti pilotare.
//
// Uso:  bridge-helper render /percorso/Plugin.vst3 uscita.wav [secondi] [nota MIDI]

#include "session.h"

#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/processdata.h"

#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

void put16(FILE* f, uint16_t v)
{
    std::fputc(v & 0xFF, f);
    std::fputc((v >> 8) & 0xFF, f);
}

void put32(FILE* f, uint32_t v)
{
    put16(f, static_cast<uint16_t>(v & 0xFFFF));
    put16(f, static_cast<uint16_t>(v >> 16));
}

// WAV PCM 16 bit, interleaved
bool writeWav16(const std::string& path, const std::vector<float>& pcm, uint16_t channels, uint32_t sampleRate)
{
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f)
        return false;
    const uint32_t dataBytes = static_cast<uint32_t>(pcm.size() * 2);
    std::fwrite("RIFF", 1, 4, f);
    put32(f, 36 + dataBytes);
    std::fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16);
    put16(f, 1); // PCM
    put16(f, channels);
    put32(f, sampleRate);
    put32(f, sampleRate * channels * 2);
    put16(f, static_cast<uint16_t>(channels * 2));
    put16(f, 16);
    std::fwrite("data", 1, 4, f);
    put32(f, dataBytes);
    for (float x : pcm)
    {
        const float c = std::max(-1.f, std::min(1.f, x));
        put16(f, static_cast<uint16_t>(static_cast<int16_t>(std::lrint(c * 32767.f))));
    }
    std::fclose(f);
    return true;
}

} // namespace

int render(const char* path, const char* outPath, double seconds, int note, bool createEditorView)
{
    PluginSession s;
    std::string error;
    if (!s.open(path, error))
    {
        std::fprintf(stderr, "apertura fallita: %s\n", error.c_str());
        return 3;
    }

    IAudioProcessor* rawProc = nullptr;
    s.component->queryInterface(IAudioProcessor::iid, reinterpret_cast<void**>(&rawProc));
    if (!rawProc)
    {
        std::fprintf(stderr, "il componente non implementa IAudioProcessor\n");
        return 4;
    }
    IPtr<IAudioProcessor> proc = owned(rawProc);

    const double sampleRate = 48000.0;
    const int32 blockSize = 512;

    ProcessSetup setup {};
    setup.processMode = kRealtime;
    setup.symbolicSampleSize = kSample32;
    setup.maxSamplesPerBlock = blockSize;
    setup.sampleRate = sampleRate;
    const tresult rSetup = proc->setupProcessing(setup);
    if (rSetup != kResultOk)
        std::fprintf(stderr, "avviso: setupProcessing ha restituito %d\n", static_cast<int>(rSetup));
    int busActivateFailures = 0;

    // Attiva tutti i bus (audio ed eventi, in e out)
    for (MediaType media : {static_cast<MediaType>(kAudio), static_cast<MediaType>(kEvent)})
        for (BusDirection dir : {static_cast<BusDirection>(kInput), static_cast<BusDirection>(kOutput)})
        {
            const int32 n = s.component->getBusCount(media, dir);
            for (int32 i = 0; i < n; ++i)
                if (s.component->activateBus(media, dir, i, true) != kResultOk)
                    ++busActivateFailures;
        }

    const tresult rActive = s.component->setActive(true);
    if (rActive != kResultOk)
        std::fprintf(stderr, "avviso: setActive(true) ha restituito %d\n", static_cast<int>(rActive));
    const tresult rProcessing = proc->setProcessing(true);

    // Opzionale: alcuni plugin avviano il motore audio solo quando esiste la view dell'editor
    IPtr<IPlugView> editorView;
    if (createEditorView && s.controller)
        editorView = owned(s.controller->createView(ViewType::kEditor));

    HostProcessData data;
    if (!data.prepare(*s.component, blockSize, kSample32))
    {
        std::fprintf(stderr, "HostProcessData::prepare fallita\n");
        return 5;
    }
    data.processMode = kRealtime;
    data.symbolicSampleSize = kSample32;

    IPtr<EventList> inEvents = owned(new EventList(32));
    IPtr<EventList> outEvents = owned(new EventList(32));
    IPtr<ParameterChanges> inParams = owned(new ParameterChanges(8));
    IPtr<ParameterChanges> outParams = owned(new ParameterChanges(8));
    data.inputEvents = inEvents;
    data.outputEvents = outEvents;
    data.inputParameterChanges = inParams;
    data.outputParameterChanges = outParams;

    ProcessContext ctx {};
    ctx.sampleRate = sampleRate;
    ctx.tempo = 120.0;
    ctx.timeSigNumerator = 4;
    ctx.timeSigDenominator = 4;
    ctx.state = ProcessContext::kPlaying | ProcessContext::kTempoValid | ProcessContext::kTimeSigValid |
                ProcessContext::kProjectTimeMusicValid;
    data.processContext = &ctx;

    if (data.numOutputs < 1 || !data.outputs)
    {
        std::fprintf(stderr, "il plugin non ha bus audio in uscita\n");
        return 6;
    }
    const int channels = data.outputs[0].numChannels;

    // Circa 2 secondi di pre-roll in tempo reale: lasciano al plugin il tempo di inizializzarsi
    const int64_t preRoll = 188 * blockSize;
    const int64_t body = static_cast<int64_t>(seconds * sampleRate);
    const int64_t noteOnAt = preRoll;
    const int64_t noteOffAt = preRoll + static_cast<int64_t>(body * 0.6);
    const int64_t total = preRoll + body;

    std::vector<float> pcm;
    pcm.reserve(static_cast<size_t>(body) * channels);

    int badResults = 0;
    int flaggedBlocks = 0;
    int firstProcess = -999;
    int64_t outEventsTotal = 0, outParamsTotal = 0;
    int eventsSent = 0, eventsRejected = 0;
    int64_t nonFinite = 0;
    double peak = 0.0, sumSq = 0.0;
    int64_t frames = 0;

    const auto t0 = std::chrono::steady_clock::now();

    for (int64_t pos = 0; pos < total; pos += blockSize)
    {
        // Come in un host reale: servi il run loop principale (molti plugin Mac completano
        // l'inizializzazione con dispatch_async sulla coda principale) e rispetta i tempi.
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, false);
        std::this_thread::sleep_until(
            t0 + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                     std::chrono::duration<double>(static_cast<double>(pos) / sampleRate)));

        inEvents->clear();

        auto addNote = [&](int64_t at, bool on) {
            if (at < pos || at >= pos + blockSize)
                return;
            Event e {};
            e.busIndex = 0;
            e.sampleOffset = static_cast<int32>(at - pos);
            e.ppqPosition = 0;
            e.flags = Event::kIsLive;
            if (on)
            {
                e.type = Event::kNoteOnEvent;
                e.noteOn.channel = 0;
                e.noteOn.pitch = static_cast<int16>(note);
                e.noteOn.tuning = 0.f;
                e.noteOn.velocity = 0.8f;
                e.noteOn.length = 0;
                e.noteOn.noteId = -1;
            }
            else
            {
                e.type = Event::kNoteOffEvent;
                e.noteOff.channel = 0;
                e.noteOff.pitch = static_cast<int16>(note);
                e.noteOff.velocity = 0.f;
                e.noteOff.noteId = -1;
                e.noteOff.tuning = 0.f;
            }
            if (inEvents->addEvent(e) == kResultOk)
                ++eventsSent;
            else
                ++eventsRejected;
        };
        addNote(noteOnAt, true);
        addNote(noteOffAt, false);

        data.numSamples = blockSize;
        ctx.projectTimeSamples = pos;
        ctx.projectTimeMusic = (static_cast<double>(pos) / sampleRate) * (ctx.tempo / 60.0);

        // Come farebbe un host: buffer di uscita a zero e flag di silenzio azzerati prima di ogni blocco
        for (int32 b = 0; b < data.numOutputs; ++b)
        {
            AudioBusBuffers& ob = data.outputs[b];
            ob.silenceFlags = 0;
            for (int32 c = 0; c < ob.numChannels; ++c)
                if (ob.channelBuffers32 && ob.channelBuffers32[c])
                    std::memset(ob.channelBuffers32[c], 0, sizeof(float) * blockSize);
        }

        const tresult pr = proc->process(data);
        if (firstProcess == -999)
            firstProcess = static_cast<int>(pr);
        if (pr != kResultOk)
            ++badResults;
        if (data.outputs[0].silenceFlags)
            ++flaggedBlocks;

        // Cosa risponde il plugin oltre all'audio (eventi e parametri in uscita)
        outEventsTotal += outEvents->getEventCount();
        outParamsTotal += outParams->getParameterCount();
        outEvents->clear();
        outParams->clearQueue();
        inParams->clearQueue();

        if (pos < preRoll)
            continue; // non registriamo il pre-roll

        const AudioBusBuffers& out = data.outputs[0];
        for (int32 i = 0; i < blockSize; ++i)
        {
            for (int c = 0; c < channels; ++c)
            {
                float v = 0.f;
                if (out.channelBuffers32 && out.channelBuffers32[c])
                    v = out.channelBuffers32[c][i];
                if (!std::isfinite(v))
                {
                    ++nonFinite;
                    v = 0.f;
                }
                peak = std::max(peak, static_cast<double>(std::fabs(v)));
                sumSq += static_cast<double>(v) * v;
                pcm.push_back(v);
            }
            ++frames;
        }
    }

    proc->setProcessing(false);
    s.component->setActive(false);

    if (!writeWav16(outPath, pcm, static_cast<uint16_t>(channels), static_cast<uint32_t>(sampleRate)))
    {
        std::fprintf(stderr, "impossibile scrivere %s\n", outPath);
        return 7;
    }

    const double rms = frames ? std::sqrt(sumSq / static_cast<double>(frames * channels)) : 0.0;
    std::printf("{\n  \"output\": \"%s\",\n  \"channels\": %d,\n  \"sample_rate\": %d,\n  \"frames\": %lld,\n"
                "  \"note\": %d,\n  \"peak\": %.6f,\n  \"rms\": %.6f,\n  \"process_not_ok\": %d,\n"
                "  \"lifecycle\": {\"setup_processing\": %d, \"bus_activate_failures\": %d, \"set_active\": %d, "
                "\"set_processing\": %d, \"first_process\": %d},\n"
                "  \"plugin_output_events\": %lld,\n  \"plugin_output_param_changes\": %lld,\n"
                "  \"realtime\": true,\n  \"editor_view_created\": %s,\n  \"events_sent\": %d,\n  \"events_rejected\": %d,\n  \"blocks_flagged_silent\": %d,\n"
                "  \"non_finite_samples\": %lld,\n  \"silent\": %s\n}\n",
                outPath, channels, static_cast<int>(sampleRate), static_cast<long long>(frames), note, peak, rms,
                badResults, static_cast<int>(rSetup), busActivateFailures, static_cast<int>(rActive),
                static_cast<int>(rProcessing), firstProcess, static_cast<long long>(outEventsTotal),
                static_cast<long long>(outParamsTotal), editorView ? "true" : "false", eventsSent, eventsRejected, flaggedBlocks, static_cast<long long>(nonFinite),
                peak < 1e-6 ? "true" : "false");
    return 0;
}
