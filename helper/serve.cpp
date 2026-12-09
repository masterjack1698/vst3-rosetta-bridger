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
#include <thread>
#include <unistd.h>
#include <vector>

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

        const size_t totalFloats = static_cast<size_t>(inCh_ + outCh_) * static_cast<size_t>(maxSamples_);
        size_ = sizeof(ShmHeader) + totalFloats * sizeof(float);

        fd_ = ::shm_open(name, O_RDWR, 0600);
        if (fd_ < 0) {
            err = std::string("shm_open fallita: ") + std::strerror(errno);
            return false;
        }

        void* ptr = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (ptr == MAP_FAILED) {
            err = std::string("mmap fallita: ") + std::strerror(errno);
            ::close(fd_);
            fd_ = -1;
            return false;
        }

        name_ = name;
        base_ = static_cast<uint8_t*>(ptr);
        auto* hdr = reinterpret_cast<ShmHeader*>(base_);
        if (hdr->magic != kShmMagic || hdr->maxSamplesPerBlock < maxSamples_) {
            err = "header shm non valido o troppo piccolo";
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

    IPtr<EventList> inEvents = owned(new EventList(64));
    IPtr<EventList> outEvents = owned(new EventList(64));
    IPtr<ParameterChanges> inParams = owned(new ParameterChanges(32));
    IPtr<ParameterChanges> outParams = owned(new ParameterChanges(32));
    ProcessContext ctx {};

    auto teardownAudio = [&]() {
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

    for (;;) {
        FrameHeader hdr {};
        if (!recvHeader(clientFd, hdr)) {
            break;
        }

        std::vector<uint8_t> payload(hdr.payload);
        if (hdr.payload > 0 && !readExact(clientFd, payload.data(), hdr.payload)) {
            break;
        }

        const auto msg = static_cast<MsgType>(hdr.type);
        if (msg == MsgType::Hello) {
            if (hdr.payload < sizeof(HelloReq)) {
                HelloAck ack { 0, 0, 0, 0 };
                sendFrame(clientFd, MsgType::HelloAck, &ack, sizeof(ack));
                continue;
            }
            HelloReq req {};
            std::memcpy(&req, payload.data(), sizeof(req));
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
            const bool ok = writeStateToComponent(session.component, session.controller, payload.data(), payload.size());
            const uint32_t okFlag = ok ? 1u : 0u;
            sendFrame(clientFd, MsgType::SetStateAck, &okFlag, sizeof(okFlag));
        } else if (msg == MsgType::GuiOpen) {
            GuiOpenAck ack { 0, 0, 0, 0 };
            if (payload.size() >= sizeof(GuiOpenReq) && session.controller) {
                GuiOpenReq req {};
                std::memcpy(&req, payload.data(), sizeof(req));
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
            if (payload.size() >= sizeof(GuiResizeReq)) {
                GuiResizeReq req {};
                std::memcpy(&req, payload.data(), sizeof(req));
                bridge_gui::WindowState st {};
                if (guiWin.resize(req.width, req.height, st)) {
                    ack.ok = 1;
                    ack.width = st.width;
                    ack.height = st.height;
                }
            }
            sendFrame(clientFd, MsgType::GuiResizeAck, &ack, sizeof(ack));
        } else if (msg == MsgType::Process) {
            ProcessAck ack { 0, -1, 0 };
            if (!proc || !procPrepared || hdr.payload < sizeof(ProcessReq)) {
                sendFrame(clientFd, MsgType::ProcessAck, &ack, sizeof(ack));
                continue;
            }

            ProcessReq preq {};
            std::memcpy(&preq, payload.data(), sizeof(preq));
            const size_t expectedSize =
                sizeof(ProcessReq) +
                static_cast<size_t>(preq.numEvents) * sizeof(ProcessEvent) +
                static_cast<size_t>(preq.numParams) * sizeof(ProcessParam);

            if (payload.size() < expectedSize) {
                sendFrame(clientFd, MsgType::ProcessAck, &ack, sizeof(ack));
                continue;
            }

            const auto* evPtr = reinterpret_cast<const ProcessEvent*>(payload.data() + sizeof(ProcessReq));
            const auto* prmPtr = reinterpret_cast<const ProcessParam*>(
                reinterpret_cast<const uint8_t*>(evPtr) + static_cast<size_t>(preq.numEvents) * sizeof(ProcessEvent));

            inEvents->clear();
            for (int32 i = 0; i < preq.numEvents; ++i) {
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

            inParams->clearQueue();
            for (int32 i = 0; i < preq.numParams; ++i) {
                const ProcessParam& pp = prmPtr[i];
                int32 index = 0;
                IParamValueQueue* q = inParams->addParameterData(pp.paramId, index);
                if (q) {
                    int32 ptIdx = 0;
                    q->addPoint(pp.sampleOffset, pp.valueNormalized, ptIdx);
                }
            }

            ctx.sampleRate = helloSampleRate;
            ctx.tempo = preq.tempo > 0 ? preq.tempo : 120.0;
            ctx.timeSigNumerator = 4;
            ctx.timeSigDenominator = 4;
            ctx.projectTimeSamples = static_cast<TSamples>(preq.projectTimeSamples);
            ctx.projectTimeMusic = preq.projectTimeMusic;
            ctx.state = preq.contextState ? preq.contextState
                                          : (ProcessContext::kPlaying | ProcessContext::kTempoValid |
                                             ProcessContext::kTimeSigValid | ProcessContext::kProjectTimeMusicValid);

            procData.numSamples = preq.numSamples;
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
                        std::memset(ob.channelBuffers32[c], 0, sizeof(float) * static_cast<size_t>(preq.numSamples));
                    }
                }
            }

            const tresult pr = proc->process(procData);
            outEvents->clear();
            outParams->clearQueue();
            inParams->clearQueue();

            ack.ok = 1;
            ack.processResult = static_cast<int32>(pr);
            ack.outSilenceFlags = (procData.numOutputs > 0 && procData.outputs) ? procData.outputs[0].silenceFlags : 0;
            sendFrame(clientFd, MsgType::ProcessAck, &ack, sizeof(ack));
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
        int clientFd = ::accept(srvFd, nullptr, nullptr);
        if (clientFd >= 0) {
            handleClient(clientFd, session);
            ::close(clientFd);
        }
        done.store(true);
        CFRunLoopStop(CFRunLoopGetMain());
    });

    while (!done.load()) {
        bridge_gui::pumpMainEventsOnce(0.05);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
    }

    if (worker.joinable()) {
        worker.join();
    }
    ::close(srvFd);
    ::unlink(sockPath);
    return 0;
}