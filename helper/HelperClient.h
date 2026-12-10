#pragma once

#include "bridge_ipc.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

// Client IPC del wrapper arm64 verso il processo bridge-helper (x86_64, sotto Rosetta).
//
// Regole di threading:
//  - prewarm(), startAsync(), setState(), getState(), gui*(), shutdown(): thread NON real-time.
//    startAsync() e prewarm() non bloccano: l'avvio dell'helper (che può richiedere diversi
//    secondi) avviene in un thread di controllo interno.
//  - processBlock(): thread audio. Non avvia nulla, non attende mai a lungo: se l'helper non è
//    pronto (o è occupato) restituisce false e il chiamante scrive silenzio.
class HelperClient {
public:
    HelperClient(std::string helperExePath, std::string originalVst3Path, int32_t inCh, int32_t outCh);
    ~HelperClient();

    HelperClient(const HelperClient&) = delete;
    HelperClient& operator=(const HelperClient&) = delete;

    void prewarm();                                          // avvia helper e connessione in background
    void startAsync(double sampleRate, int32_t maxSamples);  // Hello + attivazione audio in background
    bool isReady() const { return ready_.load(std::memory_order_acquire); }

    bool setState(const std::vector<uint8_t>& blob); // se l'helper non è pronto, lo mette in coda
    bool getState(std::vector<uint8_t>& outBlob);    // false se l'helper non è pronto

    bool guiOpen(int32_t preferredWidth, int32_t preferredHeight, const char* title,
                 int32_t& outWidth, int32_t& outHeight, bool& outCanResize);
    bool guiClose();
    bool guiResize(int32_t width, int32_t height, int32_t& outWidth, int32_t& outHeight);

    bool processBlock(Steinberg::Vst::ProcessData& data,
                      const std::vector<bridge_ipc::ProcessEvent>& events,
                      const std::vector<bridge_ipc::ProcessParam>& params,
                      uint64_t& outSilenceFlags);

    void shutdown();

private:
    struct Setup {
        double sampleRate = 48000.0;
        int32_t maxSamples = 512;
        bool operator==(const Setup& o) const { return sampleRate == o.sampleRate && maxSamples == o.maxSamples; }
    };

    // --- thread di controllo ---
    void workerMain();
    bool ensureConnection();          // fase A: avvia il figlio e si connette al socket
    bool doHello(const Setup& s);     // fase B: shm + Hello/HelloAck + stato in coda + ready_
    void applyPendingState();
    void startGuiRetry(int32_t w, int32_t h, const char* title); // called when guiOpen fails
    void stopGuiRetry();                                           // called when guiOpen succeeds
    bool sendStateOnSocket(int fd, const std::vector<uint8_t>& blob, int timeoutMs);
    bool recvFrameWait(int fd, bridge_ipc::FrameHeader& hdr, std::vector<uint8_t>& payload, int timeoutMs);
    void dropConnection();            // chiude il socket e termina il figlio
    void killChild(int graceMs = 0);

    // chiamare con ioMtx_ posseduto
    void breakLocked();

    std::string helperExePath_;
    std::string originalVst3Path_;
    int32_t inCh_ = 0;
    int32_t outCh_ = 0;

    // thread di controllo
    std::thread worker_;
    std::mutex cvMtx_;
    std::condition_variable cv_;
    std::atomic<bool> stop_ { false };
    bool threadStarted_ = false; // cvMtx_
    bool setupPending_ = false;  // cvMtx_
    Setup pendingSetup_;         // cvMtx_
    std::atomic<bool> restartRequested_ { false };
    Setup lastSetup_;            // solo worker
    bool haveLastSetup_ = false; // solo worker
    Setup activeSetup_;          // solo worker
    bool haveActiveSetup_ = false;

    // I/O con l'helper (ioMtx_)
    std::mutex ioMtx_;
    int sockFd_ = -1;
    uint8_t* shmBase_ = nullptr;
    size_t shmSize_ = 0;
    int32_t maxSamples_ = 0;
    std::atomic<bool> ready_ { false };
    std::atomic<bool> connected_ { false };

    // stato in coda (stateMtx_)
    std::mutex stateMtx_;
    std::vector<uint8_t> pendingState_;
    bool hasPendingState_ = false;

    // Retry GUI: se la DAW apre l'editor prima che l'helper sia pronto,
    // riproviamo periodicamente finché non ha successo.
    std::atomic<bool> guiRetryPending_ { false };
    std::mutex guiRetryMtx_;
    int32_t guiRetryWidth_ = 0;
    int32_t guiRetryHeight_ = 0;
    std::string guiRetryTitle_;

    // solo worker (e shutdown dopo il join)
    pid_t childPid_ = -1;
    std::string sockPath_;
};