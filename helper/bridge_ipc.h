// helper/bridge_ipc.h
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace bridge_ipc {

    enum class MsgType : uint32_t {
        Hello        = 1,
        HelloAck     = 2,
        GetState     = 3,
        GetStateResp = 4,
        SetState     = 5,
        SetStateAck  = 6,
        // 7, 8: riservati (ex protocollo Process/ProcessAck su socket, rimosso:
        // l'audio oggi viaggia in shared memory con i contatori reqSeq/ackSeq)
        Shutdown     = 9,
        GuiOpen      = 20,
        GuiOpenAck   = 21,
        GuiClose     = 22,
        GuiCloseAck  = 23,
        GuiResize    = 24,
        GuiResizeAck = 25
        // 100: riservato (ex MsgType::Error, mai inviato)
    };

    #pragma pack(push, 1)
    struct FrameHeader {
        uint32_t type;    // MsgType
        uint32_t payload; // byte seguenti l'header
    };

    struct HelloReq {
        double sampleRate;
        int32_t maxSamplesPerBlock;
        int32_t numInChannels;
        int32_t numOutChannels;
        char shmName[128]; // es. "/vst3b_12345_0" (POSIX shm_open: breve su macOS)
    };

    struct HelloAck {
        int32_t ok;
        int32_t actualInChannels;
        int32_t actualOutChannels;
        uint32_t latencySamples;
    };

    struct ProcessEvent {
        uint32_t type;        // 1 = NoteOn, 2 = NoteOff
        int32_t busIndex;
        int32_t sampleOffset;
        int16_t channel;
        int16_t pitch;
        float velocity;
        float tuning;
        int32_t noteId;
    };

    struct ProcessParam {
        uint32_t paramId;
        int32_t sampleOffset;
        double valueNormalized;
    };

    // NB: numSamples/numEvents/numParams/tempo/context e l'esito del process
    // NON viaggiano più in struct dedicate: vivono direttamente nei campi
    // di ShmHeader (vedi più sotto) e vengono sincronizzati con reqSeq/ackSeq.

    struct GuiOpenReq {
        int32_t preferredWidth;
        int32_t preferredHeight;
        char title[128];
    };

    struct GuiOpenAck {
        int32_t ok;
        int32_t width;
        int32_t height;
        int32_t canResize;
    };

    struct GuiCloseAck {
        int32_t ok;
    };

    struct GuiResizeReq {
        int32_t width;
        int32_t height;
    };

    struct GuiResizeAck {
        int32_t ok;
        int32_t width;
        int32_t height;
    };

    // Capacità predefinite degli array in coda alla SHM (events, params).
    // Unico punto di definizione: usato sia dai default di ShmHeader sia da
    // HelperClient::doHello, per evitare desync tra client e server.
    constexpr uint32_t kDefaultMaxEvents = 1024;
    constexpr uint32_t kDefaultMaxParams = 8192;

    // Layout della memoria condivisa:
    // [ShmHeader]
    // [float * numInChannels * maxSamplesPerBlock]   (input audio)
    // [float * numOutChannels * maxSamplesPerBlock]  (output audio)
    struct ShmHeader {
        uint32_t magic = 0;
        int32_t maxSamplesPerBlock = 0;
        int32_t numInChannels = 0;
        int32_t numOutChannels = 0;
        std::atomic<uint32_t> blockCounter { 0 };

        // Sincronizzazione real-time senza socket
        std::atomic<uint32_t> reqSeq { 0 };
        std::atomic<uint32_t> ackSeq { 0 };

        // Metadati blocco corrente (scritti dal wrapper prima di incrementare reqSeq)
        int32_t numSamples = 0;
        int32_t numEvents = 0;
        int32_t numParams = 0;
        uint32_t contextState = 0;
        double tempo = 120.0;
        double projectTimeSamples = 0.0;
        double projectTimeMusic = 0.0;

        // Esito blocco (scritto dall'helper prima di aggiornare ackSeq)
        int32_t processOk = 0;
        int32_t processResult = -1;
        uint64_t outSilenceFlags = 0;

        // Capacità massime array in coda alla SHM
        uint32_t maxEvents = kDefaultMaxEvents;
        uint32_t maxParams = kDefaultMaxParams;
    };
    
    inline size_t shmAudioBytes(int32_t inCh, int32_t outCh, int32_t maxSamples) {
        const size_t totalFloats = static_cast<size_t>(std::max(0, inCh) + std::max(0, outCh)) *
                                static_cast<size_t>(std::max(0, maxSamples));
        return totalFloats * sizeof(float);
    }

    inline ProcessEvent* shmEventsPtr(uint8_t* base, int32_t inCh, int32_t outCh, int32_t maxSamples) {
        return reinterpret_cast<ProcessEvent*>(base + sizeof(ShmHeader) + shmAudioBytes(inCh, outCh, maxSamples));
    }

    inline ProcessParam* shmParamsPtr(uint8_t* base, int32_t inCh, int32_t outCh, int32_t maxSamples, uint32_t maxEvents) {
        auto* evBase = reinterpret_cast<uint8_t*>(shmEventsPtr(base, inCh, outCh, maxSamples));
        return reinterpret_cast<ProcessParam*>(evBase + static_cast<size_t>(maxEvents) * sizeof(ProcessEvent));
    }

    inline size_t shmTotalBytes(int32_t inCh, int32_t outCh, int32_t maxSamples,
                                uint32_t maxEvents = kDefaultMaxEvents,
                                uint32_t maxParams = kDefaultMaxParams) {
        return sizeof(ShmHeader) +
            shmAudioBytes(inCh, outCh, maxSamples) +
            static_cast<size_t>(maxEvents) * sizeof(ProcessEvent) +
            static_cast<size_t>(maxParams) * sizeof(ProcessParam);
    }

    #pragma pack(pop)

    constexpr uint32_t kShmMagic = 0x56335348; // 'V3SH'

    inline bool writeExact(int fd, const void* buf, size_t len) {
        const auto* p = static_cast<const uint8_t*>(buf);
        size_t sent = 0;
        while (sent < len) {
            ssize_t n = ::send(fd, p + sent, len - sent, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    inline bool readExact(int fd, void* buf, size_t len) {
        auto* p = static_cast<uint8_t*>(buf);
        size_t got = 0;
        while (got < len) {
            ssize_t n = ::recv(fd, p + got, len - got, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            got += static_cast<size_t>(n);
        }
        return true;
    }

    inline bool sendFrame(int fd, MsgType type, const void* payload, uint32_t payloadLen) {
        FrameHeader hdr { static_cast<uint32_t>(type), payloadLen };
        if (!writeExact(fd, &hdr, sizeof(hdr))) return false;
        if (payloadLen > 0 && payload) {
            if (!writeExact(fd, payload, payloadLen)) return false;
        }
        return true;
    }

    inline bool recvHeader(int fd, FrameHeader& hdr) {
        return readExact(fd, &hdr, sizeof(hdr));
    }
}