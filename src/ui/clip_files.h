#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cliplite::ui {

// A clip as the library shows it.
struct ClipFile {
    std::wstring id;  // file name
    std::wstring path;
    std::string game;
    std::string date;
    std::wstring dur;
    uint64_t size = 0;
    int64_t duration_ms = 0;
    int64_t time_ms = 0;    // when it was recorded, since 1970 (UTC)
    std::wstring picture;  // JPEG file, "" until it is made
};

// "02:05", "01:02:05"
std::wstring format_duration(int64_t ms);

// Monitors for the source list: number and "Display N \u00B7 WxH".
std::vector<std::pair<int, std::wstring>> enumerate_displays();

// Every playable clip in `dir`, newest first.
std::vector<ClipFile> list_clips(const std::wstring& dir);

// Reads the clip folder and makes the pictures on a thread of its own, so that
// the window never waits for a disk. Posts `message` to `window` when take() has
// something new.
class ClipScanner {
public:
    struct News {
        std::optional<std::vector<ClipFile>> clips;
        std::vector<std::pair<std::wstring, std::wstring>> pictures;  // clip id, file
    };
    ClipScanner(HWND window, UINT message, std::wstring dir);
    ~ClipScanner();
    void scan();
    News take();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// What stops `name` from being a file name; empty when it is fine.
std::wstring name_problem(const std::wstring& name);
std::wstring trimmed(std::wstring s);

// One attempt at moving a clip to the Recycle Bin or renaming it, together with
// the files that belong to it. `final` says that trying again is pointless.
struct FileResult {
    bool ok = false;
    bool final = false;
    std::wstring message;
};
FileResult delete_clip(HWND owner, const std::wstring& path);
FileResult rename_clip(const std::wstring& path, const std::wstring& new_path);
// Puts the file on the clipboard, as Explorer's Copy does.
bool copy_clip(HWND owner, const std::wstring& path);

}  // namespace cliplite::ui
