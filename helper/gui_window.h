#pragma once

#include "pluginterfaces/vst/ivsteditcontroller.h"
#include <cstdint>
#include <string>


namespace bridge_gui {

struct WindowState {
    bool open = false;
    int32_t width = 0;
    int32_t height = 0;
    bool canResize = false;
};

class FloatingEditorWindow {
public:
    struct Impl;
    FloatingEditorWindow();
    ~FloatingEditorWindow();

    FloatingEditorWindow(const FloatingEditorWindow&) = delete;
    FloatingEditorWindow& operator=(const FloatingEditorWindow&) = delete;

    // Apre o porta in primo piano la finestra sul main thread.
    bool open(Steinberg::Vst::IEditController* controller,
              int32_t preferredWidth,
              int32_t preferredHeight,
              const std::string& title,
              WindowState& outState);

    // Chiude la finestra e stacca/rilascia la IPlugView sul main thread.
    bool close();

    // Ridimensiona la finestra/vista sul main thread.
    bool resize(int32_t width, int32_t height, WindowState& outState);

private:
    Impl* impl_ = nullptr;

};

void pumpMainEventsOnce(double timeoutSec);

} // namespace bridge_gui