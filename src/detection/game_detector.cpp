#include "cliplite/detection/game_detector.h"

#include <algorithm>
#include <cctype>

#include "cliplite/detection/game_namer.h"
#include "cliplite/util/win_utf8.h"

namespace cliplite::detection {

DetectedApp GameDetector::detect_foreground() {
    DetectedApp app;
    app.win = query_foreground();
    if (!app.win.valid) return app;
    if (last_.win.valid && last_.win.hwnd == app.win.hwnd && last_.win.pid == app.win.pid &&
        last_.win.title == app.win.title && last_.win.fullscreen == app.win.fullscreen &&
        last_.win.exe_path == app.win.exe_path) {
        return last_;
    }

    std::string path = cliplite::util::wide_to_utf8(app.win.exe_path);
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    app.cls = classify_process(app.win.exe_name, path, app.win.title, app.win.fullscreen);
    app.display_name =
        name_application(app.win.exe_path, app.win.title, app.win.exe_name);
    app.is_game = (app.cls == ProcessClass::Game);
    last_ = app;
    return app;
}

std::string GameDetector::display_name_for(const WindowInfo& win) {
    return name_application(win.exe_path, win.title, win.exe_name);
}

}  // namespace cliplite::detection
