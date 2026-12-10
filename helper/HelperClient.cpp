#include "HelperClient.h"
#include "bridge_ipc.h"

#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <crt_externs.h>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

// Rosetta compila al primo avvio e il plugin x86_64 può essere lento a caricarsi: finestre generose.
constexpr int kConnectTimeoutMs = 60000;
constexpr int kHelloTimeoutMs = 90000;
constexpr int kStateTimeoutMs = 10000;
constexpr int kProcessTimeoutMs = 200;

std::atomic<uint32_t> gSeq { 0 };

void clientLogf(const char* fmt, ...)
{
    // File aperto una volta sola in append (vedi nota in wrapper.cpp::logf).
    static FILE* f = std::fopen("/tmp/vst3-bridge.log", "a");
    if (!f)
        return;
    std::fprintf(f, "[pid %d] [client] ", static_cast<int>(::getpid()));
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fflush(f);
}

void setSockTimeouts(int fd, int recvMs, int sendMs)
{
    timeval rv {};
    rv.tv_sec = recvMs / 1000;
    rv.tv_usec = (recvMs % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rv, sizeof rv);
    timeval sv {};
    sv.tv_sec = sendMs / 1000;
    sv.tv_usec = (sendMs % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sv, sizeof sv);
}

bool pollReadable(int fd, int ms)
{
    pollfd p {};
    p.fd = fd;
    p.events = POLLIN;
    const int r = ::poll(&p, 1, ms);
    return r > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR));
}

long elapsedMs(std::chrono::steady_clock::time_point t0)
{
    return static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
}

} // namespace

HelperClient::HelperClient(std::string helperExePath, std::string originalVst3Path, int32_t inCh, int32_t outCh)
    : helperExePath_(std::move(helperExePath))
    , originalVst3Path_(std::move(originalVst3Path))
    , inCh_(std::max<int32_t>(0, inCh))
    , outCh_(std::max<int32_t>(0, outCh))
{
}

HelperClient::~HelperClient()
{
    shutdown();
}

// ---------------------------------------------------------------------------------
// API non real-time
// ---------------------------------------------------------------------------------
void HelperClient::prewarm()
{
    {
        std::lock_guard<std::mutex> g(cvMtx_);
        if (stop_.load())
            return;
        if (!threadStarted_)
        {
            threadStarted_ = true;
            worker_ = std::thread([this] { workerMain(); });
        }
    }
    cv_.notify_one();
}

void HelperClient::startAsync(double sampleRate, int32_t maxSamples)
{
    {
        std::lock_guard<std::mutex> g(cvMtx_);
        if (stop_.load())
            return;
        pendingSetup_.sampleRate = sampleRate > 0.0 ? sampleRate : 48000.0;
        pendingSetup_.maxSamples = std::max<int32_t>(1, maxSamples);
        setupPending_ = true;
        if (!threadStarted_)
        {
            threadStarted_ = true;
            worker_ = std::thread([this] { workerMain(); });
        }
    }
    cv_.notify_one();
}

bool HelperClient::setState(const std::vector<uint8_t>& blob)
{
    // Lo stato viene sempre ricordato: se l'helper non è ancora pronto lo invierà il worker
    // prima dell'attivazione, come farebbe un host.
    {
        std::lock_guard<std::mutex> g(stateMtx_);
        pendingState_ = blob;
        hasPendingState_ = true;
    }
    if (!ready_.load(std::memory_order_acquire))
        return true;

    std::lock_guard<std::mutex> io(ioMtx_);
    if (!ready_.load() || sockFd_ < 0)
        return true;

    std::vector<uint8_t> b;
    {
        std::lock_guard<std::mutex> g(stateMtx_);
        if (!hasPendingState_)
            return true;
        b = pendingState_;
        hasPendingState_ = false;
    }
    setSockTimeouts(sockFd_, kStateTimeoutMs, kStateTimeoutMs);
    const bool ok = sendStateOnSocket(sockFd_, b, kStateTimeoutMs);
    if (!ok)
    {
        clientLogf("setState live fallito");
        {
            std::lock_guard<std::mutex> g(stateMtx_);
            pendingState_ = b;
            hasPendingState_ = true;
        }
        breakLocked();
        return false;
    }
    setSockTimeouts(sockFd_, kProcessTimeoutMs, kProcessTimeoutMs);
    return true;
}

bool HelperClient::getState(std::vector<uint8_t>& outBlob)
{
    outBlob.clear();
    if (!ready_.load(std::memory_order_acquire))
        return false;

    std::lock_guard<std::mutex> io(ioMtx_);
    if (!ready_.load() || sockFd_ < 0)
        return false;

    setSockTimeouts(sockFd_, kStateTimeoutMs, kStateTimeoutMs);
    bool ok = bridge_ipc::sendFrame(sockFd_, bridge_ipc::MsgType::GetState, nullptr, 0);
    bridge_ipc::FrameHeader hdr {};
    std::vector<uint8_t> payload;
    ok = ok && recvFrameWait(sockFd_, hdr, payload, kStateTimeoutMs) &&
         static_cast<bridge_ipc::MsgType>(hdr.type) == bridge_ipc::MsgType::GetStateResp &&
         payload.size() >= sizeof(uint32_t);
    if (!ok)
    {
        clientLogf("getState fallito");
        breakLocked();
        return false;
    }
    setSockTimeouts(sockFd_, kProcessTimeoutMs, kProcessTimeoutMs);

    uint32_t okFlag = 0;
    std::memcpy(&okFlag, payload.data(), sizeof(okFlag));
    if (okFlag == 0)
        return false;
    outBlob.assign(payload.begin() + sizeof(uint32_t), payload.end());
    return true;
}

void HelperClient::shutdown()
{
    stopGuiRetry(); // ferma prima il retry, poi shut down del worker
    {
        std::lock_guard<std::mutex> g(cvMtx_);
        stop_.store(true);
    }
    cv_.notify_all();
    if (worker_.joinable())
        worker_.join();

    {
        std::lock_guard<std::mutex> io(ioMtx_);
        ready_.store(false);
        if (sockFd_ >= 0)
        {
            bridge_ipc::sendFrame(sockFd_, bridge_ipc::MsgType::Shutdown, nullptr, 0);
            ::close(sockFd_);
            sockFd_ = -1;
        }
        if (shmBase_)
        {
            ::munmap(shmBase_, shmSize_);
            shmBase_ = nullptr;
            shmSize_ = 0;
        }
    }
    connected_.store(false);
    killChild(300);
    if (!sockPath_.empty())
    {
        ::unlink(sockPath_.c_str());
        sockPath_.clear();
    }
}

// ---------------------------------------------------------------------------------
// Thread audio
// ---------------------------------------------------------------------------------
bool HelperClient::processBlock(ProcessData& data,
                                const std::vector<bridge_ipc::ProcessEvent>& events,
                                const std::vector<bridge_ipc::ProcessParam>& params,
                                uint64_t& outSilenceFlags)
{
    if (!ready_.load(std::memory_order_acquire))
        return false;

    std::unique_lock<std::mutex> lk(ioMtx_, std::try_to_lock);
    if (!lk.owns_lock())
        return false; // un'operazione di stato o riavvio è in corso: questo blocco sarà silenzio

    if (!ready_.load() || sockFd_ < 0 || !shmBase_ || data.numSamples <= 0 || data.numSamples > maxSamples_)
        return false;

    auto* shdr = reinterpret_cast<bridge_ipc::ShmHeader*>(shmBase_);
    if (shdr->magic != bridge_ipc::kShmMagic || shdr->maxEvents == 0 || shdr->maxParams == 0)
        return false;

    // 1) input audio dalla DAW alla shared memory
    // Hoist del base pointer: inChannel() lo ricomputava per ogni canale.
    float* inBase = reinterpret_cast<float*>(shmBase_ + sizeof(bridge_ipc::ShmHeader));
    for (int32_t c = 0; c < inCh_; ++c)
    {
        float* dst = inBase + static_cast<size_t>(c) * static_cast<size_t>(maxSamples_);
        const float* src = (data.numInputs > 0 && data.inputs && data.inputs[0].channelBuffers32 &&
                            c < data.inputs[0].numChannels)
                               ? data.inputs[0].channelBuffers32[c]
                               : nullptr;
        if (src)
            std::memcpy(dst, src, sizeof(float) * static_cast<size_t>(data.numSamples));
        else
            std::memset(dst, 0, sizeof(float) * static_cast<size_t>(data.numSamples));
    }

    // 2) eventi, parametri e contesto direttamente in shared memory (zero syscall su socket)
    const uint32_t maxEv = shdr->maxEvents;
    const uint32_t maxPrm = shdr->maxParams;
    const uint32_t numEvents = std::min<uint32_t>(static_cast<uint32_t>(events.size()), maxEv);
    const uint32_t numParams = std::min<uint32_t>(static_cast<uint32_t>(params.size()), maxPrm);

    auto* shmEv = bridge_ipc::shmEventsPtr(shmBase_, inCh_, outCh_, maxSamples_);
    auto* shmPrm = bridge_ipc::shmParamsPtr(shmBase_, inCh_, outCh_, maxSamples_, maxEv);

    if (numEvents > 0)
        std::memcpy(shmEv, events.data(), static_cast<size_t>(numEvents) * sizeof(bridge_ipc::ProcessEvent));
    if (numParams > 0)
        std::memcpy(shmPrm, params.data(), static_cast<size_t>(numParams) * sizeof(bridge_ipc::ProcessParam));

    shdr->numSamples = data.numSamples;
    shdr->numEvents = static_cast<int32_t>(numEvents);
    shdr->numParams = static_cast<int32_t>(numParams);
    if (data.processContext)
    {
        shdr->projectTimeSamples = static_cast<double>(data.processContext->projectTimeSamples);
        shdr->projectTimeMusic = data.processContext->projectTimeMusic;
        shdr->tempo = (data.processContext->state & ProcessContext::kTempoValid) ? data.processContext->tempo : 120.0;
        shdr->contextState = data.processContext->state;
    }
    else
    {
        shdr->projectTimeSamples = 0.0;
        shdr->projectTimeMusic = 0.0;
        shdr->tempo = 120.0;
        shdr->contextState = ProcessContext::kPlaying | ProcessContext::kTempoValid;
    }

    shdr->processOk = 0;
    shdr->processResult = -1;
    shdr->outSilenceFlags = 0;

    const uint32_t targetSeq = shdr->reqSeq.fetch_add(1, std::memory_order_release) + 1;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    int spins = 0;
    while (shdr->ackSeq.load(std::memory_order_acquire) != targetSeq)
    {
        if (++spins < 2000)
        {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }
        else
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                breakLocked();
                return false;
            }
            std::this_thread::yield();
        }
    }

    shdr->blockCounter.fetch_add(1, std::memory_order_relaxed);
    if (shdr->processOk == 0)
        return false;

    // 3) output audio dalla shared memory ai buffer della DAW
    float* outBase = inBase + static_cast<size_t>(inCh_) * static_cast<size_t>(maxSamples_);
    for (int32_t c = 0; c < outCh_; ++c)
    {
        const float* src = outBase + static_cast<size_t>(c) * static_cast<size_t>(maxSamples_);
        float* dst = (data.numOutputs > 0 && data.outputs && data.outputs[0].channelBuffers32 &&
                      c < data.outputs[0].numChannels)
                         ? data.outputs[0].channelBuffers32[c]
                         : nullptr;
        if (dst)
            std::memcpy(dst, src, sizeof(float) * static_cast<size_t>(data.numSamples));
    }
    outSilenceFlags = shdr->outSilenceFlags;
    return true;
}

// chiamare con ioMtx_ posseduto: una risposta persa o in ritardo lascia il flusso fuori sincrono,
// quindi si abbandona la connessione e si chiede al worker di ricostruirla.
void HelperClient::breakLocked()
{
    clientLogf("connessione con l'helper interrotta: richiedo il riavvio");
    ready_.store(false);
    connected_.store(false);
    if (sockFd_ >= 0)
    {
        ::close(sockFd_);
        sockFd_ = -1;
    }
    restartRequested_.store(true);
    cv_.notify_one();
}

// ---------------------------------------------------------------------------------
// Thread di controllo
// ---------------------------------------------------------------------------------
void HelperClient::workerMain()
{
    // Fase A subito: l'helper parte e carica il plugin mentre il progetto è ancora in apertura.
    if (!ensureConnection())
        clientLogf("avvio helper fallito (si ritenterà alla prossima richiesta)");

    int consecutiveFailures = 0;
    for (;;)
    {
        Setup s;
        bool have = false;
        bool forceReconnect = false;
        {
            std::unique_lock<std::mutex> lk(cvMtx_);
            cv_.wait_for(lk, std::chrono::milliseconds(500), [&] {
                return stop_.load() || setupPending_ || restartRequested_.load();
            });
            if (stop_.load())
                return;
            if (setupPending_)
            {
                s = pendingSetup_;
                setupPending_ = false;
                lastSetup_ = s;
                haveLastSetup_ = true;
                have = true;
            }
            else if (restartRequested_.exchange(false) && haveLastSetup_)
            {
                s = lastSetup_;
                have = true;
                forceReconnect = true;
            }
        }
        if (!have)
            continue;

        if (forceReconnect)
        {
            // backoff crescente per non ripartire in loop se l'helper continua a cadere
            if (++consecutiveFailures > 5)
            {
                clientLogf("troppi riavvii dell'helper: rinuncio (silenzio fino al prossimo setupProcessing)");
                consecutiveFailures = 0;
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300 * consecutiveFailures));
            dropConnection();
        }

        if (!connected_.load() && !ensureConnection())
        {
            clientLogf("connessione all'helper non riuscita");
            continue;
        }
        if (ready_.load() && haveActiveSetup_ && activeSetup_ == s && !forceReconnect)
            continue; // già attivo con gli stessi parametri

        if (doHello(s))
        {
            activeSetup_ = s;
            haveActiveSetup_ = true;
            consecutiveFailures = 0;
        }
        else
        {
            clientLogf("attivazione dell'helper fallita");
            dropConnection(); // al prossimo giro ripartirà da zero
        }
    }
}

// Fase A: avvia bridge-helper (x86_64 sotto Rosetta) e si connette al suo socket.
bool HelperClient::ensureConnection()
{
    if (connected_.load())
        return true;
    killChild();

    if (::access(helperExePath_.c_str(), X_OK) != 0)
    {
        clientLogf("helper non eseguibile: %s (errno=%d)", helperExePath_.c_str(), errno);
        return false;
    }

    const uint32_t id = ++gSeq;
    char sockBuf[104];
    std::snprintf(sockBuf, sizeof(sockBuf), "/tmp/v3b_%d_%u.sock", static_cast<int>(::getpid()), id);
    sockPath_ = sockBuf;
    ::unlink(sockBuf);

    // posix_spawn invece di fork: Ableton ha molti thread e molti file aperti.
    // CLOEXEC_DEFAULT impedisce al figlio di ereditarli; stdout/stderr finiscono in un log.
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/tmp/vst3-bridge-helper.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);

    const char* argv[] = { helperExePath_.c_str(), "serve", originalVst3Path_.c_str(), sockBuf, nullptr };
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, helperExePath_.c_str(), &fa, &attr, const_cast<char* const*>(argv),
                                 *_NSGetEnviron());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (rc != 0)
    {
        clientLogf("posix_spawn fallita: %s", std::strerror(rc));
        return false;
    }
    childPid_ = pid;
    clientLogf("helper avviato: pid=%d sock=%s vst3=%s", static_cast<int>(pid), sockBuf,
               originalVst3Path_.c_str());

    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sockBuf, sizeof(addr.sun_path) - 1);

    const auto t0 = std::chrono::steady_clock::now();
    int fd = -1;
    while (!stop_.load())
    {
        int status = 0;
        if (::waitpid(childPid_, &status, WNOHANG) == childPid_)
        {
            if (WIFEXITED(status))
                clientLogf("l'helper è uscito con codice %d prima della connessione", WEXITSTATUS(status));
            else if (WIFSIGNALED(status))
                clientLogf("l'helper è terminato dal segnale %d prima della connessione", WTERMSIG(status));
            childPid_ = -1;
            return false;
        }

        const int s = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0)
        {
            clientLogf("socket fallita: errno=%d (%s)", errno, std::strerror(errno));
            killChild();
            return false;
        }
        const int one = 1;
        ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); // niente SIGPIPE dentro Ableton
        if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
        {
            fd = s;
            break;
        }
        ::close(s);
        if (elapsedMs(t0) > kConnectTimeoutMs)
        {
            clientLogf("connect scaduta dopo %d ms su %s", kConnectTimeoutMs, sockBuf);
            killChild();
            return false;
        }
        ::usleep(20000);
    }
    if (fd < 0)
        return false; // shutdown richiesto

    ::unlink(sockBuf); // la connessione è stabilita: il file non serve più
    sockPath_.clear();
    setSockTimeouts(fd, 5000, 5000);
    {
        std::lock_guard<std::mutex> io(ioMtx_);
        sockFd_ = fd;
    }
    connected_.store(true);
    clientLogf("connesso all'helper dopo %ld ms", elapsedMs(t0));
    return true;
}
constexpr int kGuiTimeoutMs = 5000;

bool HelperClient::guiOpen(int32_t preferredWidth, int32_t preferredHeight, const char* title,
                             int32_t& outWidth, int32_t& outHeight, bool& outCanResize)
{
    outWidth = 0;
    outHeight = 0;
    outCanResize = false;
    if (!ready_.load(std::memory_order_acquire))
    {
        // L'helper non è ancora pronto: avvia un retry periodico.
        startGuiRetry(preferredWidth, preferredHeight, title ? title : "");
        return false;
    }

    // La finestra si apre: ferma ogni eventuale retry in corso.
    stopGuiRetry();

    std::lock_guard<std::mutex> io(ioMtx_);
    if (!ready_.load() || sockFd_ < 0)
        return false;

    bridge_ipc::GuiOpenReq req {};
    req.preferredWidth = preferredWidth;
    req.preferredHeight = preferredHeight;
    if (title && title[0] != '\0')
        std::strncpy(req.title, title, sizeof(req.title) - 1);

    setSockTimeouts(sockFd_, kGuiTimeoutMs, kGuiTimeoutMs);
    bridge_ipc::FrameHeader hdr {};
    std::vector<uint8_t> payload;
    bridge_ipc::GuiOpenAck ack {};
    const bool ok = bridge_ipc::sendFrame(sockFd_, bridge_ipc::MsgType::GuiOpen, &req, sizeof(req)) &&
                    recvFrameWait(sockFd_, hdr, payload, kGuiTimeoutMs) &&
                    static_cast<bridge_ipc::MsgType>(hdr.type) == bridge_ipc::MsgType::GuiOpenAck &&
                    payload.size() >= sizeof(ack);
    setSockTimeouts(sockFd_, kProcessTimeoutMs, kProcessTimeoutMs);

    if (!ok)
    {
        clientLogf("guiOpen fallita");
        breakLocked();
        return false;
    }

    std::memcpy(&ack, payload.data(), sizeof(ack));
    if (ack.ok == 0)
        return false;

    outWidth = ack.width;
    outHeight = ack.height;
    outCanResize = ack.canResize != 0;
    return true;
}

bool HelperClient::guiClose()
{
    if (!ready_.load(std::memory_order_acquire))
        return false;

    std::lock_guard<std::mutex> io(ioMtx_);
    if (sockFd_ < 0)
        return true;

    setSockTimeouts(sockFd_, kGuiTimeoutMs, kGuiTimeoutMs);
    bridge_ipc::FrameHeader hdr {};
    std::vector<uint8_t> payload;
    bridge_ipc::GuiCloseAck ack {};
    const bool ok = bridge_ipc::sendFrame(sockFd_, bridge_ipc::MsgType::GuiClose, nullptr, 0) &&
                    recvFrameWait(sockFd_, hdr, payload, kGuiTimeoutMs) &&
                    static_cast<bridge_ipc::MsgType>(hdr.type) == bridge_ipc::MsgType::GuiCloseAck &&
                    payload.size() >= sizeof(ack);
    if (sockFd_ >= 0)
        setSockTimeouts(sockFd_, kProcessTimeoutMs, kProcessTimeoutMs);

    if (!ok)
    {
        clientLogf("guiClose fallita");
        breakLocked();
        return false;
    }

    std::memcpy(&ack, payload.data(), sizeof(ack));
    return ack.ok != 0;
}

bool HelperClient::guiResize(int32_t width, int32_t height, int32_t& outWidth, int32_t& outHeight)
{
    outWidth = width;
    outHeight = height;
    if (!ready_.load(std::memory_order_acquire))
        return false;

    std::lock_guard<std::mutex> io(ioMtx_);
    if (!ready_.load() || sockFd_ < 0)
        return false;

    bridge_ipc::GuiResizeReq req {};
    req.width = width;
    req.height = height;

    setSockTimeouts(sockFd_, kGuiTimeoutMs, kGuiTimeoutMs);
    bridge_ipc::FrameHeader hdr {};
    std::vector<uint8_t> payload;
    bridge_ipc::GuiResizeAck ack {};
    const bool ok = bridge_ipc::sendFrame(sockFd_, bridge_ipc::MsgType::GuiResize, &req, sizeof(req)) &&
                    recvFrameWait(sockFd_, hdr, payload, kGuiTimeoutMs) &&
                    static_cast<bridge_ipc::MsgType>(hdr.type) == bridge_ipc::MsgType::GuiResizeAck &&
                    payload.size() >= sizeof(ack);
    setSockTimeouts(sockFd_, kProcessTimeoutMs, kProcessTimeoutMs);

    if (!ok)
    {
        clientLogf("guiResize fallita");
        breakLocked();
        return false;
    }

    std::memcpy(&ack, payload.data(), sizeof(ack));
    if (ack.ok == 0)
        return false;

    outWidth = ack.width;
    outHeight = ack.height;
    return true;
}

// Fase B: memoria condivisa, Hello/HelloAck e, per ultimo, ready_.
bool HelperClient::doHello(const Setup& s)
{
    // L'audio smette di toccare il socket: da qui in poi lo usa solo questo thread.
    {
        std::lock_guard<std::mutex> io(ioMtx_);
        ready_.store(false);
    }

    applyPendingState(); // prima dell'attivazione, come farebbe un host

    const uint32_t id = ++gSeq;
    char shmBuf[32];
    std::snprintf(shmBuf, sizeof(shmBuf), "/v3b_%d_%u", static_cast<int>(::getpid()), id);

    const size_t size = bridge_ipc::shmTotalBytes(inCh_, outCh_, s.maxSamples,
                                                  bridge_ipc::kDefaultMaxEvents,
                                                  bridge_ipc::kDefaultMaxParams);

    const int shmFd = ::shm_open(shmBuf, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (shmFd < 0)
    {
        clientLogf("shm_open fallita: errno=%d (%s)", errno, std::strerror(errno));
        return false;
    }
    if (::ftruncate(shmFd, static_cast<off_t>(size)) != 0)
    {
        clientLogf("ftruncate fallita: errno=%d (%s)", errno, std::strerror(errno));
        ::close(shmFd);
        ::shm_unlink(shmBuf);
        return false;
    }
    void* mapped = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0);
    ::close(shmFd);
    if (mapped == MAP_FAILED)
    {
        clientLogf("mmap fallita: errno=%d (%s)", errno, std::strerror(errno));
        ::shm_unlink(shmBuf);
        return false;
    }
    uint8_t* base = static_cast<uint8_t*>(mapped);
    std::memset(base, 0, size);
    auto* shdr = reinterpret_cast<bridge_ipc::ShmHeader*>(base);
    shdr->magic = bridge_ipc::kShmMagic;
    shdr->maxSamplesPerBlock = s.maxSamples;
    shdr->numInChannels = inCh_;
    shdr->numOutChannels = outCh_;
    shdr->blockCounter.store(0, std::memory_order_relaxed);
    shdr->reqSeq.store(0, std::memory_order_relaxed);
    shdr->ackSeq.store(0, std::memory_order_relaxed);
    shdr->maxEvents = bridge_ipc::kDefaultMaxEvents;
    shdr->maxParams = bridge_ipc::kDefaultMaxParams;

    bridge_ipc::HelloReq hello {};
    hello.sampleRate = s.sampleRate;
    hello.maxSamplesPerBlock = s.maxSamples;
    hello.numInChannels = inCh_;
    hello.numOutChannels = outCh_;
    std::strncpy(hello.shmName, shmBuf, sizeof(hello.shmName) - 1);

    const auto t0 = std::chrono::steady_clock::now();
    bridge_ipc::FrameHeader rhdr {};
    std::vector<uint8_t> payload;
    bridge_ipc::HelloAck ack {};
    bool ok = bridge_ipc::sendFrame(sockFd_, bridge_ipc::MsgType::Hello, &hello, sizeof(hello)) &&
              recvFrameWait(sockFd_, rhdr, payload, kHelloTimeoutMs) &&
              static_cast<bridge_ipc::MsgType>(rhdr.type) == bridge_ipc::MsgType::HelloAck &&
              payload.size() >= sizeof(ack);
    if (ok)
    {
        std::memcpy(&ack, payload.data(), sizeof(ack));
        ok = ack.ok != 0;
    }
    ::shm_unlink(shmBuf); // il server l'ha già mappata: così non resta nulla in giro se Ableton cade
    if (!ok)
    {
        clientLogf("HelloAck non valido o scaduto (type=%u payload=%zu ok=%d)", static_cast<unsigned>(rhdr.type),
                   payload.size(), static_cast<int>(ack.ok));
        ::munmap(base, size);
        return false;
    }

    uint8_t* oldBase = nullptr;
    size_t oldSize = 0;
    {
        std::lock_guard<std::mutex> io(ioMtx_);
        oldBase = shmBase_;
        oldSize = shmSize_;
        shmBase_ = base;
        shmSize_ = size;
        maxSamples_ = s.maxSamples;
        setSockTimeouts(sockFd_, kProcessTimeoutMs, kProcessTimeoutMs);
        ready_.store(true, std::memory_order_release);
    }
    if (oldBase)
        ::munmap(oldBase, oldSize);

    clientLogf("helper pronto dopo %ld ms (sr=%.1f block=%d, uscite=%d, latenza=%u)", elapsedMs(t0), s.sampleRate,
               s.maxSamples, static_cast<int>(ack.actualOutChannels), static_cast<unsigned>(ack.latencySamples));
    return true;
}

void HelperClient::startGuiRetry(int32_t w, int32_t h, const char* title)
{
    std::lock_guard<std::mutex> g(guiRetryMtx_);
    if (guiRetryPending_.load())
        return; // già in corso
    guiRetryWidth_ = w;
    guiRetryHeight_ = h;
    guiRetryTitle_ = title ? title : "";
    guiRetryPending_.store(true);
    clientLogf("guiRetry avviato: riproverò ad aprire la finestra (%dx%d '%s') ogni 500 ms",
               w, h, guiRetryTitle_.c_str());

    // Thread di retry: prova ogni 500 ms finché non ha successo o viene fermato.
    std::thread([this]() {
        while (guiRetryPending_.load(std::memory_order_acquire) && !stop_.load(std::memory_order_acquire))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (!guiRetryPending_.load(std::memory_order_acquire) || stop_.load(std::memory_order_acquire))
                break;
            if (ready_.load(std::memory_order_acquire))
            {
                // Helper pronto: prova ad aprire la finestra.
                int32_t outW = 0, outH = 0;
                bool canResize = false;
                if (guiOpen(guiRetryWidth_, guiRetryHeight_, guiRetryTitle_.c_str(), outW, outH, canResize))
                {
                    clientLogf("guiRetry successo: finestra aperta (%dx%d)", outW, outH);
                    stopGuiRetry();
                    return;
                }
            }
        }
        clientLogf("guiRetry terminato");
    }).detach();
}

void HelperClient::stopGuiRetry()
{
    if (guiRetryPending_.exchange(false))
    {
        clientLogf("guiRetry fermato");
    }
}

void HelperClient::applyPendingState()
{
    std::vector<uint8_t> blob;
    {
        std::lock_guard<std::mutex> g(stateMtx_);
        if (!hasPendingState_)
            return;
        blob = pendingState_;
        hasPendingState_ = false;
    }
    // L'helper accetta lo stato solo dopo aver caricato il plugin: finestra lunga.
    if (!sendStateOnSocket(sockFd_, blob, kHelloTimeoutMs))
    {
        clientLogf("invio dello stato in coda fallito: resta in attesa");
        std::lock_guard<std::mutex> g(stateMtx_);
        pendingState_ = blob;
        hasPendingState_ = true;
        return;
    }
    clientLogf("stato inoltrato all'helper: %zu byte", blob.size());
}

bool HelperClient::sendStateOnSocket(int fd, const std::vector<uint8_t>& blob, int timeoutMs)
{
    if (fd < 0)
        return false;
    const uint32_t len = static_cast<uint32_t>(blob.size());
    if (!bridge_ipc::sendFrame(fd, bridge_ipc::MsgType::SetState, len > 0 ? blob.data() : nullptr, len))
        return false;
    bridge_ipc::FrameHeader hdr {};
    std::vector<uint8_t> payload;
    if (!recvFrameWait(fd, hdr, payload, timeoutMs) ||
        static_cast<bridge_ipc::MsgType>(hdr.type) != bridge_ipc::MsgType::SetStateAck ||
        payload.size() < sizeof(uint32_t))
        return false;
    uint32_t ok = 0;
    std::memcpy(&ok, payload.data(), sizeof(ok));
    return ok != 0;
}

// Attende un frame completo a fette di 100 ms, così lo shutdown non resta bloccato.
bool HelperClient::recvFrameWait(int fd, bridge_ipc::FrameHeader& hdr, std::vector<uint8_t>& payload,
                                 int timeoutMs)
{
    const auto t0 = std::chrono::steady_clock::now();
    while (!pollReadable(fd, 100))
    {
        if (stop_.load() || elapsedMs(t0) >= timeoutMs)
            return false;
    }
    if (!bridge_ipc::recvHeader(fd, hdr))
        return false;
    if (hdr.payload > 256u * 1024u * 1024u)
        return false;
    payload.resize(hdr.payload);
    if (hdr.payload > 0 && !bridge_ipc::readExact(fd, payload.data(), hdr.payload))
        return false;
    return true;
}

void HelperClient::dropConnection()
{
    {
        std::lock_guard<std::mutex> io(ioMtx_);
        ready_.store(false);
        if (sockFd_ >= 0)
        {
            ::close(sockFd_);
            sockFd_ = -1;
        }
    }
    connected_.store(false);
    haveActiveSetup_ = false;
    killChild();
}

void HelperClient::killChild(int graceMs)
{
    if (childPid_ <= 0)
        return;
    const pid_t pid = childPid_;
    int status = 0;

    for (int waited = 0; waited < graceMs; waited += 10)
    {
        if (::waitpid(pid, &status, WNOHANG) == pid)
        {
            childPid_ = -1;
            return;
        }
        ::usleep(10000);
    }

    ::kill(pid, SIGTERM);
    for (int i = 0; i < 50; ++i)
    {
        const pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid || w < 0)
        {
            childPid_ = -1;
            return;
        }
        ::usleep(10000);
    }
    ::kill(pid, SIGKILL);
    ::waitpid(pid, &status, 0);
    childPid_ = -1;
}
