#!/bin/bash

bridge-helper meta "/Library/Audio/Plug-Ins/VST3/MODO BASS.vst3" > build/bridge.meta  
./tools/assemble_stub.sh build/bridge.meta "$HOME/Library/Audio/Plug-Ins/VST3/MODO BASS Bridge.vst3"
sudo rm -rf "/Library/Audio/Plug-Ins/VST3/MODO BASS Bridge.vst3"
sudo mv "$HOME/Library/Audio/Plug-Ins/VST3/MODO BASS Bridge.vst3" "/Library/Audio/Plug-Ins/VST3"
