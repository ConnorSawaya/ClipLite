#pragma once

#include <string>

#include "cliplite/detection/process_classifier.h"
#include "cliplite/detection/window_info.h"

namespace cliplite::detection {

struct DetectedApp {
    WindowInfo win;
    ProcessClass cls = ProcessClass::Unknown;
    std::string display_name;
    bool is_game = false;
};

// Observes the foreground window and produces a classified, human-named result.
class GameDetector {
public:
    // Cheap enough to call every second: a program is only looked up again when
    // another window, title or size shows up.
    DetectedApp detect_foreground();

    // Human-readable name for an arbitrary window (used for tray status).
    static std::string display_name_for(const WindowInfo& win);

private:
    DetectedApp last_;
};

}  // namespace cliplite::detection
