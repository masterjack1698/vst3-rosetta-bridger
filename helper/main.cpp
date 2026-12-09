// bridge-helper, passo 1: carica un bundle .vst3 (x86_64) e stampa in JSON
// le informazioni della factory e di tutte le classi esposte.
//
// Uso:  bridge-helper dump /percorso/Plugin.vst3
//
// Usa solo le interfacce stabili di pluginterfaces (IPluginFactory 1/2),
// non le classi di hosting dell'SDK.

#include <CoreFoundation/CoreFoundation.h>

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/base/ipluginbase.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace Steinberg;

namespace {

// Le stringhe di PClassInfo sono array a lunghezza fissa e possono non avere il terminatore.
template <size_t N>
std::string fixedStr(const char (&a)[N])
{
    return std::string(a, strnlen(a, N));
}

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

std::string cfToString(CFStringRef s)
{
    if (!s)
        return {};
    char buf[1024];
    if (CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8))
        return buf;
    return {};
}

// Su macOS il TUID è l1..l4 in big-endian (layout non-COM). Gli stessi quattro interi
// compaiono in Ableton come Uid/Fields.0 ... Fields.3.
void tuidToFields(const char* tuid, uint32_t out[4])
{
    for (int i = 0; i < 4; ++i)
    {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(tuid) + i * 4;
        out[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    }
}

using GetFactoryFn = IPluginFactory* (*)();
using BundleEntryFn = bool (*)(CFBundleRef);
using BundleExitFn = bool (*)();

int dump(const char* path)
{
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault, reinterpret_cast<const UInt8*>(path), static_cast<CFIndex>(std::strlen(path)), true);
    if (!url)
    {
        std::fprintf(stderr, "percorso non valido: %s\n", path);
        return 2;
    }
    CFBundleRef bundle = CFBundleCreate(kCFAllocatorDefault, url);
    CFRelease(url);
    if (!bundle)
    {
        std::fprintf(stderr, "impossibile aprire il bundle: %s\n", path);
        return 2;
    }

    CFErrorRef err = nullptr;
    if (!CFBundleLoadExecutableAndReturnError(bundle, &err))
    {
        std::string why = err ? cfToString(CFErrorCopyDescription(err)) : "sconosciuto";
        std::fprintf(stderr, "caricamento fallito (architettura sbagliata?): %s\n", why.c_str());
        CFRelease(bundle);
        return 3;
    }

    auto entry = reinterpret_cast<BundleEntryFn>(CFBundleGetFunctionPointerForName(bundle, CFSTR("bundleEntry")));
    auto exitFn = reinterpret_cast<BundleExitFn>(CFBundleGetFunctionPointerForName(bundle, CFSTR("bundleExit")));
    auto getFactory = reinterpret_cast<GetFactoryFn>(CFBundleGetFunctionPointerForName(bundle, CFSTR("GetPluginFactory")));

    if (!getFactory)
    {
        std::fprintf(stderr, "GetPluginFactory non trovato: non sembra un VST3\n");
        CFBundleUnloadExecutable(bundle);
        CFRelease(bundle);
        return 4;
    }
    if (entry && !entry(bundle))
    {
        std::fprintf(stderr, "bundleEntry ha restituito false\n");
        CFBundleUnloadExecutable(bundle);
        CFRelease(bundle);
        return 4;
    }

    IPluginFactory* factory = getFactory();
    if (!factory)
    {
        std::fprintf(stderr, "GetPluginFactory ha restituito null\n");
        if (exitFn)
            exitFn();
        CFBundleUnloadExecutable(bundle);
        CFRelease(bundle);
        return 5;
    }

    IPluginFactory2* factory2 = nullptr;
    if (factory->queryInterface(IPluginFactory2::iid, reinterpret_cast<void**>(&factory2)) != kResultOk)
        factory2 = nullptr;

    PFactoryInfo finfo;
    const bool haveFactoryInfo = factory->getFactoryInfo(&finfo) == kResultOk;

    std::printf("{\n  \"bundle\": \"%s\",\n", jsonEscape(path).c_str());
    if (haveFactoryInfo)
    {
        std::printf("  \"factory\": {\"vendor\": \"%s\", \"url\": \"%s\", \"email\": \"%s\", \"flags\": %d},\n",
                    jsonEscape(fixedStr(finfo.vendor)).c_str(), jsonEscape(fixedStr(finfo.url)).c_str(),
                    jsonEscape(fixedStr(finfo.email)).c_str(), static_cast<int>(finfo.flags));
    }
    std::printf("  \"classes\": [\n");

    const int32 count = factory->countClasses();
    bool first = true;
    for (int32 i = 0; i < count; ++i)
    {
        PClassInfo ci;
        if (factory->getClassInfo(i, &ci) != kResultOk)
            continue;

        uint32_t f[4];
        tuidToFields(ci.cid, f);

        std::printf("%s    {\n", first ? "" : ",\n");
        first = false;
        std::printf("      \"index\": %d,\n", static_cast<int>(i));
        std::printf("      \"cid\": \"%08X%08X%08X%08X\",\n", f[0], f[1], f[2], f[3]);
        std::printf("      \"ableton_uid_u32\": [%u, %u, %u, %u],\n", f[0], f[1], f[2], f[3]);
        std::printf("      \"ableton_uid_i32\": [%d, %d, %d, %d],\n", static_cast<int32_t>(f[0]),
                    static_cast<int32_t>(f[1]), static_cast<int32_t>(f[2]), static_cast<int32_t>(f[3]));
        std::printf("      \"category\": \"%s\",\n", jsonEscape(fixedStr(ci.category)).c_str());
        std::printf("      \"name\": \"%s\",\n", jsonEscape(fixedStr(ci.name)).c_str());
        std::printf("      \"cardinality\": %d", static_cast<int>(ci.cardinality));

        PClassInfo2 ci2;
        if (factory2 && factory2->getClassInfo2(i, &ci2) == kResultOk)
        {
            std::printf(",\n      \"vendor\": \"%s\",\n", jsonEscape(fixedStr(ci2.vendor)).c_str());
            std::printf("      \"version\": \"%s\",\n", jsonEscape(fixedStr(ci2.version)).c_str());
            std::printf("      \"sdk_version\": \"%s\",\n", jsonEscape(fixedStr(ci2.sdkVersion)).c_str());
            std::printf("      \"sub_categories\": \"%s\",\n", jsonEscape(fixedStr(ci2.subCategories)).c_str());
            std::printf("      \"class_flags\": %u", static_cast<unsigned>(ci2.classFlags));
        }
        std::printf("\n    }");
    }
    std::printf("\n  ]\n}\n");

    if (factory2)
        factory2->release();
    factory->release();
    if (exitFn)
        exitFn();
    CFBundleUnloadExecutable(bundle);
    CFRelease(bundle);
    return 0;
}

} // namespace

// definite in inspect.cpp e render.cpp
int inspect(const char* path);
int dumpMeta(const char* path);
int render(const char* path, const char* outWav, double seconds, int note, bool createEditorView);
int serve(const char* pluginPath, const char* sockPath);

int main(int argc, char** argv)
    {
        if (argc == 3 && std::strcmp(argv[1], "dump") == 0)
            return dump(argv[2]);
        if (argc == 3 && std::strcmp(argv[1], "inspect") == 0)
            return inspect(argv[2]);
        if (argc == 3 && std::strcmp(argv[1], "meta") == 0)
            return dumpMeta(argv[2]);
        if (argc == 4 && std::strcmp(argv[1], "serve") == 0)
            return serve(argv[2], argv[3]);
        if (argc >= 4 && argc <= 7 && std::strcmp(argv[1], "render") == 0)
        {
            std::vector<const char*> args;
            bool withView = false;
            for (int i = 2; i < argc; ++i)
            {
                if (std::strcmp(argv[i], "--view") == 0)
                    withView = true;
                else
                    args.push_back(argv[i]);
            }
            if (args.size() >= 2 && args.size() <= 4)
            {
                const std::string outName = args[1];
                if (outName.size() < 4 || outName.compare(outName.size() - 4, 4, ".wav") != 0)
                {
                    std::fprintf(stderr, "il terzo argomento deve essere il file di uscita, con estensione .wav (ricevuto: %s)\n",
                                args[1]);
                    return 1;
                }
                const double seconds = args.size() >= 3 ? std::atof(args[2]) : 3.0;
                const int note = args.size() >= 4 ? std::atoi(args[3]) : 48;
                return render(args[0], args[1], seconds, note, withView);
            }
        }

        std::fprintf(stderr,
                    "uso: %s dump|inspect|meta /percorso/Plugin.vst3\n"
                    "     %s serve /percorso/Plugin.vst3 /percorso/socket.sock\n"
                    "     %s render /percorso/Plugin.vst3 uscita.wav [secondi] [nota MIDI] [--view]\n",
                    argv[0], argv[0], argv[0]);
        return 1;
}
