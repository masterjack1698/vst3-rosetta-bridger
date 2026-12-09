cmake_minimum_required(VERSION 3.20)
project(vst3_bridge LANGUAGES CXX OBJCXX)

if(NOT APPLE)
  message(FATAL_ERROR "Questo progetto è solo per macOS")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 17)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)

# Checkout dell'SDK VST3 (con --recursive)
set(VST3_SDK_DIR "${CMAKE_SOURCE_DIR}/third_party/vst3sdk" CACHE PATH "Percorso del VST3 SDK")

# --- Sorgenti dell'SDK compilati direttamente (niente CMake dell'SDK) ---------
# pluginterfaces: definizioni degli IID di base
file(GLOB PLUGINTERFACES_BASE_SRC "${VST3_SDK_DIR}/pluginterfaces/base/*.cpp")

# base: FObject, String, ecc. (servono a hostclasses/plugprovider)
file(GLOB SDK_BASE_SRC
  "${VST3_SDK_DIR}/base/source/*.cpp"
  "${VST3_SDK_DIR}/base/thread/source/*.cpp")

# hosting: Module, PluginFactory, HostApplication, PlugProvider, ConnectionProxy, ...
file(GLOB SDK_HOSTING_SRC "${VST3_SDK_DIR}/public.sdk/source/vst/hosting/*.cpp")
list(FILTER SDK_HOSTING_SRC EXCLUDE REGEX "module_(linux|win32)\\.cpp$")

# utility: conversione stringhe usata da Module
file(GLOB SDK_UTILITY_SRC "${VST3_SDK_DIR}/public.sdk/source/vst/utility/*.cpp")

# common: Steinberg::StringConvert, ThreadChecker (usati da utility e ConnectionProxy).
# Escludo i file di altre piattaforme e openurl (richiede framework aggiuntivi).
file(GLOB SDK_COMMON_SRC "${VST3_SDK_DIR}/public.sdk/source/common/*.cpp")
list(FILTER SDK_COMMON_SRC EXCLUDE REGEX "(openurl|_win32|_win|_linux)\\.cpp$")

set(SDK_EXTRA_SRC
  "${VST3_SDK_DIR}/public.sdk/source/vst/hosting/module_mac.mm"
  "${VST3_SDK_DIR}/public.sdk/source/vst/vstinitiids.cpp")   # IID delle interfacce VST

set(THREADCHECKER_MAC "${VST3_SDK_DIR}/public.sdk/source/common/threadchecker_mac.mm")
if(EXISTS "${THREADCHECKER_MAC}")
  list(APPEND SDK_EXTRA_SRC "${THREADCHECKER_MAC}")
else()
  message(WARNING "threadchecker_mac.mm non trovato in public.sdk/source/common")
endif()

# module_mac.mm richiede ARC (altrimenti: "#error ... automatic reference counting")
set_source_files_properties(
  "${VST3_SDK_DIR}/public.sdk/source/vst/hosting/module_mac.mm"
  "${CMAKE_SOURCE_DIR}/helper/gui_window.mm"
  PROPERTIES COMPILE_OPTIONS "-fobjc-arc")

# --- helper x86_64 (gira sotto Rosetta, carica il plugin Intel) ---------------
add_executable(bridge-helper
  helper/main.cpp
  helper/inspect.cpp
  helper/render.cpp
  helper/meta.cpp
  helper/dump_meta.cpp
  helper/serve.cpp
  helper/gui_window.mm
  ${PLUGINTERFACES_BASE_SRC}
  ${SDK_BASE_SRC}
  ${SDK_HOSTING_SRC}
  ${SDK_UTILITY_SRC}
  ${SDK_COMMON_SRC}
  ${SDK_EXTRA_SRC})

target_include_directories(bridge-helper PRIVATE "${VST3_SDK_DIR}" "${CMAKE_SOURCE_DIR}/helper")

# L'SDK si aspetta DEVELOPMENT o RELEASE definito
target_compile_definitions(bridge-helper PRIVATE
  $<$<CONFIG:Debug>:DEVELOPMENT=1>
  $<$<NOT:$<CONFIG:Debug>>:RELEASE=1>)

target_link_libraries(bridge-helper PRIVATE
  "-framework CoreFoundation"
  "-framework Foundation"
  "-framework CoreAudio"
  "-framework AppKit")

# Architettura per target: l'helper è sempre x86_64.
set_target_properties(bridge-helper PROPERTIES OSX_ARCHITECTURES x86_64)

# --- wrapper arm64 (finto plugin che Ableton nativo carica) -------------------
set(WRAPPER_SRC
  "${CMAKE_SOURCE_DIR}/helper/wrapper.cpp"
  "${CMAKE_SOURCE_DIR}/helper/HelperClient.cpp"
  "${CMAKE_SOURCE_DIR}/helper/meta.cpp")

set(SDK_VST_WRAPPER_SRC
  "${VST3_SDK_DIR}/public.sdk/source/vst/vstaudioeffect.cpp"
  "${VST3_SDK_DIR}/public.sdk/source/vst/vstbus.cpp"
  "${VST3_SDK_DIR}/public.sdk/source/vst/vstcomponent.cpp"
  "${VST3_SDK_DIR}/public.sdk/source/vst/vstcomponentbase.cpp"
  "${VST3_SDK_DIR}/public.sdk/source/vst/vsteditcontroller.cpp"
  "${VST3_SDK_DIR}/public.sdk/source/vst/vstparameters.cpp"
  "${VST3_SDK_DIR}/public.sdk/source/vst/vstinitiids.cpp")

add_library(bridge-wrapper MODULE
  ${WRAPPER_SRC}
  ${PLUGINTERFACES_BASE_SRC}
  ${SDK_BASE_SRC}
  ${SDK_COMMON_SRC}
  ${SDK_VST_WRAPPER_SRC})

target_include_directories(bridge-wrapper PRIVATE "${VST3_SDK_DIR}" "${CMAKE_SOURCE_DIR}/wrapper")

target_compile_definitions(bridge-wrapper PRIVATE
  $<$<CONFIG:Debug>:DEVELOPMENT=1>
  $<$<NOT:$<CONFIG:Debug>>:RELEASE=1>)

target_link_libraries(bridge-wrapper PRIVATE "-framework CoreFoundation")

# Il wrapper è sempre arm64; PREFIX/SUFFIX vuoti-ish: il bundle .vst3 lo assembla tools/assemble_stub.sh
set_target_properties(bridge-wrapper PROPERTIES
  OSX_ARCHITECTURES arm64
  PREFIX ""
  SUFFIX ".so"
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
