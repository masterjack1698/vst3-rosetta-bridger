// Sessione di plugin: carica il bundle, crea host minimale, istanzia processore e controller
// (connessi tra loro da PlugProvider). Usata dai comandi che hanno bisogno di un plugin vivo.
#pragma once

#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"

#include <iostream>
#include <memory>
#include <string>

using namespace Steinberg;
using namespace Steinberg::Vst;

class PluginSession
{
public:
    // L'ordine dei membri è importante: vengono distrutti in ordine inverso
    // (controller, component, provider, host, e per ultimo il Module che scarica il bundle).
    std::shared_ptr<VST3::Hosting::Module> module;
    IPtr<HostApplication> hostApp;
    IPtr<PlugProvider> provider;
    IPtr<IComponent> component;
    IPtr<IEditController> controller;
    VST3::Hosting::ClassInfo audioClass;

    bool open(const char* path, std::string& error)
    {
        module = VST3::Hosting::Module::create(path, error);
        if (!module)
            return false;

        HostApplication* raw = new HostApplication();
        hostApp = owned(raw);
        PluginContextFactory::instance().setPluginContext(raw);

        const auto& factory = module->getFactory();
        factory.setHostContext(raw);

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
            error = "nessuna Audio Module Class nella factory";
            return false;
        }

        PlugProvider::setErrorStream(&std::cerr);
        provider = owned(new PlugProvider(factory, audioClass));
        if (!provider->initialize())
        {
            error = "PlugProvider::initialize fallita (licenza? vedi messaggi su stderr)";
            return false;
        }
        component = provider->getComponentPtr();
        controller = provider->getControllerPtr();
        if (!component)
        {
            error = "componente nullo";
            return false;
        }
        return true;
    }

    ~PluginSession() { PluginContextFactory::instance().setPluginContext(nullptr); }
};
