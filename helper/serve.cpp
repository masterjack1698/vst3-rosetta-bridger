// helper/serve.cpp
#include "bridge_ipc.h"
#include "gui_window.h"
#include "session.h"

#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/processdata.h"
#include "public.sdk/source/common/memorystream.h"

#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <pthread/qos.h>

using namespace Steinberg;
using namespace Steinberg::Vst;
using namespace bridge_ipc;

namespace {

class ShmAudioBuffer {
public:
    ~ShmAudioBuffer() { close(); }

    bool attach(const char* name, int32_t maxSamples, int32_t inCh, int32_t outCh, std::string& err) {
        close();
        if (!name || name[0] == '\0' || maxSamples <= 0) {
            err = "parametri shm non validi";
            return false;
        }
        inCh_ = std::max<int32_t>(0, inCh);
        outCh_ = std::max<int32_t>(0, outCh);
        maxSamples_ = maxSamples;

        fd_ = ::shm_open(name, O_RDWR, 0600);
        if (fd_ < 0) {
            err = std::string("shm_open fallita: ") + std::strerror(errno);
            return false;
        }

        struct stat st {};
        if (::fstat(fd_, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(ShmHeader))) {
            err = "fstat shm fallita o dimensione non valida";
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        size_ = static_cast<size_t>(st.st_size);

        void* ptr = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (ptr == MAP_FAILED) {
            err = std::string("mmap fallita: ") + std::strerror(errno);
            ::close(fd_);
            fd_ = -1;
            size_ = 0;
            return false;
        }

        name_ = name;
        base_ = static_cast<uint8_t*>(ptr);
        auto* hdr = header();
        if (!hdr || hdr->magic != kShmMagic || hdr->maxSamplesPerBlock < maxSamples_) {
            err = "header shm non valido o troppo piccolo";
            close();
            return false;
        }

        const size_t minExpected = shmTotalBytes(inCh_, outCh_, maxSamples_, hdr->maxEvents, hdr->maxParams);
        if (size_ < minExpected) {
            err = "dimensione shm inferiore a quella attesa";
            close();
            return false;
        }

        float* floats = reinterpret_cast<float*>(base_ + sizeof(ShmHeader));
        inPtrs_.resize(static_cast<size_t>(inCh_), nullptr);
        for (int32_t c = 0; c < inCh_; ++c) {
            inPtrs_[static_cast<size_t>(c)] = floats + static_cast<size_t>(c) * static_cast<size_t>(maxSamples_);
        }
        outPtrs_.resize(static_cast<size_t>(outCh_), nullptr);
        for (int32_t c = 0; c < outCh_; ++c) {
            outPtrs_[static_cast<size_t>(c)] =
                floats + static_cast<size_t>(inCh_ + c) * static_cast<size_t>(maxSamples_);
        }
        return true;
    }

    void close() {
        if (base_ && base_ != MAP_FAILED && size_ > 0) {
            ::munmap(base_, size_);
        }
        base_ = nullptr;
        size_ = 0;
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        inPtrs_.clear();
        outPtrs_.clear();
        name_.clear();
        inCh_ = 0;
        outCh_ = 0;
        maxSamples_ = 0;
    }

    bool isAttached() const { return base_ != nullptr && base_ != MAP_FAILED; }

    ShmHeader* header() {
        return base_ ? reinterpret_cast<ShmHeader*>(base_) : nullptr;
    }

    const ProcessEvent* eventsPtr() const {
        auto* hdr = const_cast<ShmAudioBuffer*>(this)->header();
        if (!base_ || !hdr) return nullptr;
        return shmEventsPtr(base_, inCh_, outCh_, maxSamples_);
    }

    const ProcessParam* paramsPtr() const {
        auto* hdr = const_cast<ShmAudioBuffer*>(this)->header();
        if (!base_ || !hdr) return nullptr;
        return shmParamsPtr(base_, inCh_, outCh_, maxSamples_, hdr->maxEvents);
    }

    float* inChannel(int32_t c) {
        return (c >= 0 && c < inCh_) ? inPtrs_[static_cast<size_t>(c)] : nullptr;
    }
    float* outChannel(int32_t c) {
        return (c >= 0 && c < outCh_) ? outPtrs_[static_cast<size_t>(c)] : nullptr;
    }

private:
    std::string name_;
    int fd_ = -1;
    uint8_t* base_ = nullptr;
    size_t size_ = 0;
    int32_t maxSamples_ = 0;
    int32_t inCh_ = 0;
    int32_t outCh_ = 0;
    std::vector<float*> inPtrs_;
    std::vector<float*> outPtrs_;
};

bool readStateFromComponent(IComponent* comp, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    if (!comp) return false;
    MemoryStream stream;
    if (comp->getState(&stream) != kResultOk) return false;
    stream.seek(0, IBStream::kIBSeekEnd, nullptr);
    int64 size = 0;
    stream.tell(&size);
    if (size <= 0) return true;
    stream.seek(0, IBStream::kIBSeekSet, nullptr);
    outBytes.resize(static_cast<size_t>(size));
    int32 readBytes = 0;
    return stream.read(outBytes.data(), static_cast<int32>(size), &readBytes) == kResultOk &&
           readBytes == static_cast<int32>(size);
}

bool writeStateToComponent(IComponent* comp, IEditController* ctrl, const uint8_t* data, size_t len) {
    if (!comp) return false;
    MemoryStream stream;
    if (len > 0 && data) {
        int32 written = 0;
        if (stream.write(const_cast<uint8_t*>(data), static_cast<int32>(len), &written) != kResultOk ||
            written != static_cast<int32>(len)) {
            return false;
        }
        stream.seek(0, IBStream::kIBSeekSet, nullptr);
    }
    if (comp->setState(&stream) != kResultOk) return false;
    if (ctrl) {
        stream.seek(0, IBStream::kIBSeekSet, nullptr);
        ctrl->setComponentState(&stream);
    }
    return true;
}

void handleClient(int clientFd, PluginSession& session) {
    IPtr<IAudioProcessor> proc;
    {
        IAudioProcessor* rawProc = nullptr;
        if (session.component &&
            session.component->queryInterface(IAudioProcessor::iid, reinterpret_cast<void**>(&rawProc)) == kResultOk &&
            rawProc) {
            proc = owned(rawProc);
        }
    }

    ShmAudioBuffer shm;
    HostProcessData procData;
    bridge_gui::FloatingEditorWindow guiWin;
    bool procPrepared = false;
    bool active = false;
    bool processing = false;
    double helloSampleRate = 48000.0;

    std::atomic<bool> rtRun { false };
    std::thread rtThread;

    IPtr<EventList> inEvents = owned(new EventList(64));
    IPtr<EventList> outEvents = owned(new EventList(64));
    IPtr<ParameterChanges> inParams = owned(new ParameterChanges(32));
    IPtr<ParameterChanges> outParams = owned(new ParameterChanges(32));
    ProcessContext ctx {};

    auto stopRtThread = [&]() {
        rtRun.store(false, std::memory_order_release);
        if (rtThread.joinable()) {
            rtThread.join();
        }
    };

    auto teardownAudio = [&]() {
        stopRtThread();
        if (proc && processing) {
            proc->setProcessing(false);
            processing = false;
        }
        if (session.component && active) {
            session.component->setActive(false);
            active = false;
        }
        procPrepared = false;
        shm.close();
    };

    auto startRtThread = [&]() {
        stopRtThread();
        ShmHeader* shdr = shm.header();
        if (!proc || !procPrepared || !shdr)
            return;

        rtRun.store(true, std::memory_order_release);
        rtThread = std::thread([&]() {
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            ShmHeader* h = shm.header();
            if (!h)
                return;

            uint32_t lastSeq = h->reqSeq.load(std::memory_order_acquire);
            while (rtRun.load(std::memory_order_acquire)) {
                const uint32_t curSeq = h->reqSeq.load(std::memory_order_acquire);
                if (curSeq == lastSeq) {
                    std::this_thread::yield();
                    continue;
                }
                lastSeq = curSeq;

                const int32_t numSamples = h->numSamples;
                const uint32_t evCount = std::min<uint32_t>(
                    static_cast<uint32_t>(std::max<int32_t>(0, h->numEvents)), h->maxEvents);
                const uint32_t prmCount = std::min<uint32_t>(
                    static_cast<uint32_t>(std::max<int32_t>(0, h->numParams)), h->maxParams);

                if (numSamples <= 0 || numSamples > h->maxSamplesPerBlock) {
                    h->processOk = 0;
                    h->processResult = -1;
                    h->outSilenceFlags = 0;
                    h->ackSeq.store(curSeq, std::memory_order_release);
                    continue;
                }

                const ProcessEvent* evPtr = shm.eventsPtr();
                const ProcessParam* prmPtr = shm.paramsPtr();

                inEvents->clear();
                if (evPtr) {
                    for (uint32_t i = 0; i < evCount; ++i) {
                        const ProcessEvent& pe = evPtr[i];
                        Event e {};
                        e.busIndex = pe.busIndex;
                        e.sampleOffset = pe.sampleOffset;
                        e.flags = Event::kIsLive;
                        if (pe.type == 1) {
                            e.type = Event::kNoteOnEvent;
                            e.noteOn.channel = pe.channel;
                            e.noteOn.pitch = pe.pitch;
                            e.noteOn.velocity = pe.velocity;
                            e.noteOn.tuning = pe.tuning;
                            e.noteOn.length = 0;
                            e.noteOn.noteId = pe.noteId;
                        } else if (pe.type == 2) {
                            e.type = Event::kNoteOffEvent;
                            e.noteOff.channel = pe.channel;
                            e.noteOff.pitch = pe.pitch;
                            e.noteOff.velocity = pe.velocity;
                            e.noteOff.tuning = pe.tuning;
                            e.noteOff.noteId = pe.noteId;
                        } else {
                            continue;
                        }
                        inEvents->addEvent(e);
                    }
                }

                inParams->clearQueue();
                if (prmPtr) {
                    for (uint32_t i = 0; i < prmCount; ++i) {
                        const ProcessParam& pp = prmPtr[i];
                        int32 index = 0;
                        IParamValueQueue* q = inParams->addParameterData(pp.paramId, index);
                        if (q) {
                            int32 ptIdx = 0;
                            q->addPoint(pp.sampleOffset, pp.valueNormalized, ptIdx);
                        }
                    }
                }

                ctx.sampleRate = helloSampleRate;
                ctx.tempo = h->tempo > 0 ? h->tempo : 120.0;
                ctx.timeSigNumerator = 4;
                ctx.timeSigDenominator = 4;
                ctx.projectTimeSamples = static_cast<TSamples>(h->projectTimeSamples);
                ctx.projectTimeMusic = h->projectTimeMusic;
                ctx.state = h->contextState ? h->contextState
                                            : (ProcessContext::kPlaying | ProcessContext::kTempoValid |
                                               ProcessContext::kTimeSigValid | ProcessContext::kProjectTimeMusicValid);

                procData.numSamples = numSamples;
                procData.processMode = kRealtime;
                procData.symbolicSampleSize = kSample32;
                procData.inputEvents = inEvents;
                procData.outputEvents = outEvents;
                procData.inputParameterChanges = inParams;
                procData.outputParameterChanges = outParams;
                procData.processContext = &ctx;

                for (int32 b = 0; b < procData.numOutputs; ++b) {
                    AudioBusBuffers& ob = procData.outputs[b];
                    ob.silenceFlags = 0;
                    for (int32 c = 0; c < ob.numChannels; ++c) {
                        if (ob.channelBuffers32 && ob.channelBuffers32[c]) {
                            std::memset(ob.channelBuffers32[c], 0,
                                        sizeof(float) * static_cast<size_t>(numSamples));
                        }
                    }
                }

                const tresult pr = proc->process(procData);
                outEvents->clear();
                outParams->clearQueue();
                inParams->clearQueue();

                h->processOk = 1;
                h->processResult = static_cast<int32>(pr);
                h->outSilenceFlags = (procData.numOutputs > 0 && procData.outputs) ? procData.outputs[0].silenceFlags : 0;
                h->ackSeq.store(curSeq, std::memory_order_release);
            }
        });
    };

    std::vector<uint8_t> payloadBuf;
    payloadBuf.reserve(65536);

    for (;;) {
        FrameHeader hdr {};
        if (!recvHeader(clientFd, hdr)) {
            break;
        }

        if (hdr.payload > 256u * 1024u * 1024u) {
            break;
        }
        payloadBuf.resize(hdr.payload);
        if (hdr.payload > 0 && !readExact(clientFd, payloadBuf.data(), hdr.payload)) {
            break;
        }
        const uint8_t* payloadData = payloadBuf.empty() ? nullptr : payloadBuf.data();
        const size_t payloadSize = payloadBuf.size();

        const auto msg = static_cast<MsgType>(hdr.type);
        if (msg == MsgType::Hello) {
            if (hdr.payload < sizeof(HelloReq)) {
                HelloAck ack { 0, 0, 0, 0 };
                sendFrame(clientFd, MsgType::HelloAck, &ack, sizeof(ack));
                continue;
            }
            HelloReq req {};
            std::memcpy(&req, payloadData, sizeof(req));
            helloSampleRate = req.sampleRate > 0.0 ? req.sampleRate : 48000.0;
            teardownAudio();

            std::string shmErr;
            if (!proc || !shm.attach(req.shmName, req.maxSamplesPerBlock, req.numInChannels, req.numOutChannels, shmErr)) {
                std::fprintf(stderr, "serve: shm attach fallita: %s\n", shmErr.c_str());
                HelloAck ack { 0, 0, 0, 0 };
                sendFrame(clientFd, MsgType::HelloAck, &ack, sizeof(ack));
                continue;
            }

            ProcessSetup setup {};
            setup.processMode = kRealtime;
            setup.symbolicSampleSize = kSample32;
            setup.maxSamplesPerBlock = req.maxSamplesPerBlock;
            setup.sampleRate = req.sampleRate;
            proc->setupProcessing(setup);

            for (MediaType media : { static_cast<MediaType>(kAudio), static_cast<MediaType>(kEvent) }) {
                for (BusDirection dir : { static_cast<BusDirection>(kInput), static_cast<BusDirection>(kOutput) }) {
                    const int32 n = session.component->getBusCount(media, dir);
                    for (int32 i = 0; i < n; ++i) {
                        session.component->activateBus(media, dir, i, true);
                    }
                }
            }

            active = (session.component->setActive(true) == kResultOk);
            processing = (proc->setProcessing(true) == kResultOk);
            procPrepared = procData.prepare(*session.component, 0, kSample32);
            if (procPrepared) {
                procData.symbolicSampleSize = kSample32;
                int32_t curIn = 0;
                for (int32 b = 0; b < procData.numInputs; ++b) {
                    for (int32 c = 0; c < procData.inputs[b].numChannels; ++c) {
                        procData.setChannelBuffer(kInput, b, c, shm.inChannel(curIn++));
                    }
                }
                int32_t curOut = 0;
                for (int32 b = 0; b < procData.numOutputs; ++b) {
                    for (int32 c = 0; c < procData.outputs[b].numChannels; ++c) {
                        procData.setChannelBuffer(kOutput, b, c, shm.outChannel(curOut++));
                    }
                }
                startRtThread();
            }

            HelloAck ack {};
            ack.ok = (procPrepared && active) ? 1 : 0;
            ack.actualInChannels = (procData.numInputs > 0 && procData.inputs) ? procData.inputs[0].numChannels : 0;
            ack.actualOutChannels = (procData.numOutputs > 0 && procData.outputs) ? procData.outputs[0].numChannels : 0;
            ack.latencySamples = proc->getLatencySamples();
            sendFrame(clientFd, MsgType::HelloAck, &ack, sizeof(ack));
        } else if (msg == MsgType::GetState) {
            std::vector<uint8_t> state;
            const bool ok = readStateFromComponent(session.component, state);
            const uint32_t okFlag = ok ? 1u : 0u;
            const uint32_t totalLen = static_cast<uint32_t>(sizeof(okFlag) + state.size());
            std::vector<uint8_t> resp(totalLen);
            std::memcpy(resp.data(), &okFlag, sizeof(okFlag));
            if (!state.empty()) {
                std::memcpy(resp.data() + sizeof(okFlag), state.data(), state.size());
            }
            sendFrame(clientFd, MsgType::GetStateResp, resp.data(), totalLen);
        } else if (msg == MsgType::SetState) {
            const bool ok = writeStateToComponent(session.component, session.controller, payloadData, payloadSize);
            const uint32_t okFlag = ok ? 1u : 0u;
            sendFrame(clientFd, MsgType::SetStateAck, &okFlag, sizeof(okFlag));
        } else if (msg == MsgType::GuiOpen) {
            GuiOpenAck ack { 0, 0, 0, 0 };
            if (payloadSize >= sizeof(GuiOpenReq) && session.controller) {
                GuiOpenReq req {};
                std::memcpy(&req, payloadData, sizeof(req));
                req.title[sizeof(req.title) - 1] = '\0';
                bridge_gui::WindowState st {};
                if (guiWin.open(session.controller.get(), req.preferredWidth, req.preferredHeight, req.title, st)) {
                    ack.ok = 1;
                    ack.width = st.width;
                    ack.height = st.height;
                    ack.canResize = st.canResize ? 1 : 0;
                }
            }
            sendFrame(clientFd, MsgType::GuiOpenAck, &ack, sizeof(ack));
        } else if (msg == MsgType::GuiClose) {
            const bool ok = guiWin.close();
            GuiCloseAck ack { ok ? 1 : 0 };
            sendFrame(clientFd, MsgType::GuiCloseAck, &ack, sizeof(ack));
        } else if (msg == MsgType::GuiResize) {
            GuiResizeAck ack { 0, 0, 0 };
            if (payloadSize >= sizeof(GuiResizeReq)) {
                GuiResizeReq req {};
                std::memcpy(&req, payloadData, sizeof(req));
                bridge_gui::WindowState st {};
                if (guiWin.resize(req.width, req.height, st)) {
                    ack.ok = 1;
                    ack.width = st.width;
                    ack.height = st.height;
                }
            }
            sendFrame(clientFd, MsgType::GuiResizeAck, &ack, sizeof(ack));
        } else if (msg == MsgType::Shutdown) {
            break;
        }
    }

    guiWin.close();
    teardownAudio();
}

} // namespace

int serve(const char* pluginPath, const char* sockPath) {
    if (!pluginPath || !sockPath || sockPath[0] == '\0') {
        std::fprintf(stderr, "uso: bridge-helper serve /percorso/Plugin.vst3 /percorso/socket.sock\n");
        return 1;
    }
    ::signal(SIGPIPE, SIG_IGN);

    ::unlink(sockPath);
    int srvFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (srvFd < 0) {
        std::perror("socket");
        return 4;
    }

    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (std::strlen(sockPath) >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "percorso socket troppo lungo\n");
        ::close(srvFd);
        return 4;
    }
    std::strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);

    if (::bind(srvFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("bind");
        ::close(srvFd);
        return 4;
    }
    if (::listen(srvFd, 4) < 0) {
        std::perror("listen");
        ::close(srvFd);
        ::unlink(sockPath);
        return 4;
    }
    std::fprintf(stderr, "serve: in ascolto su %s, carico %s\n", sockPath, pluginPath);

    PluginSession session;
    std::string err;
    if (!session.open(pluginPath, err)) {
        std::fprintf(stderr, "serve: apertura plugin fallita: %s\n", err.c_str());
        ::close(srvFd);
        ::unlink(sockPath);
        return 3;
    }
    std::fprintf(stderr, "serve: plugin pronto\n");

    std::atomic<bool> done { false };
    std::thread worker([&]() {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        int clientFd = ::accept(srvFd, nullptr, nullptr);
        if (clientFd >= 0) {
            handleClient(clientFd, session);
            ::close(clientFd);
        }
        done.store(true);
        CFRunLoopStop(CFRunLoopGetMain());
    });

    // Loop principale: gestisce eventi AppKit in tutte le modalità (incluso tracking per menu popup)
    while (!done.load()) {
        // Prima: processa eventi di tracking (menu, drag, resize)
        // usando la modalità di tracking di NSApplication
        bridge_gui::pumpMainEventsOnce(0.02);
        
        // Secondo: processa il run loop principale con timeout breve
        // per non bloccare troppo a lungo ma mantenere reattività
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
        
        // Terzo: processa di nuovo eventi di tracking se ce ne sono
        // (alcuni eventi popup possono essere in coda dopo il run loop)
        bridge_gui::pumpMainEventsOnce(0.005);
    }

    if (worker.joinable()) {
        worker.join();
    }
    ::close(srvFd);
    ::unlink(sockPath);
    return 0;
}