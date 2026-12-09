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
        Process      = 7,
        ProcessAck   = 8,
        Shutdown     = 9,
        GuiOpen      = 20,
        GuiOpenAck   = 21,
        GuiClose     = 22,
        GuiCloseAck  = 23,
        GuiResize    = 24,
        GuiResizeAck = 25,
        Error        = 100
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

    struct ProcessReq {
        int32_t numSamples;
        int32_t numEvents;
        int32_t numParams;
        double projectTimeSamples;
        double projectTimeMusic;
        double tempo;
        uint32_t contextState;
    };

    struct ProcessAck {
        int32_t ok;
        int32_t processResult;
        uint64_t outSilenceFlags;
    };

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

    // Layout della memoria condivisa:
    // [ShmHeader]
    // [float * numInChannels * maxSamplesPerBlock]   (input audio)
    // [float * numOutChannels * maxSamplesPerBlock]  (output audio)
    struct ShmHeader {
        uint32_t magic;
        int32_t maxSamplesPerBlock;
        int32_t numInChannels;
        int32_t numOutChannels;
        std::atomic<uint32_t> blockCounter;
    };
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