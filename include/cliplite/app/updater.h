#pragma once

#include <windows.h>

#include <string>

namespace cliplite::app {

// May an update be installed now? It restarts ClipLite, which takes a moment and
// empties the replay buffer: never during a game, otherwise after a short pause of
// mouse and keyboard. An open library is closed and opened again, so that waits longer.
constexpr bool quiet_moment(bool playing, bool library_open, ULONGLONG idle_ms) {
    return !playing && idle_ms >= (library_open ? 5 * 60'000u : 15'000u);
}

// Keeps ClipLite.exe up to date from its GitHub releases.
//
// Looking and downloading happen in a second, short-lived ClipLite.exe
// (--fetch-update), so that the network code never takes memory from the recorder.
// It leaves a checked ClipLite.new.exe beside the program. install() then swaps the
// two and starts the new one; the old one is deleted by it.
class Updater {
public:
    enum class News { kNone, kReady, kUpToDate, kFailed };

    ~Updater();

    // `extra` is passed on to every ClipLite.exe this starts. Clears away what the
    // last update left behind.
    void start(const std::wstring& extra);
    // Starts looking, unless it already is.
    void check();
    // Once a second: tells once how a check ended.
    News poll();
    // A newer version waits on the disk.
    bool ready() const { return ready_; }
    // Swaps the programs and starts the new one, with its library open if asked to;
    // then this one has to exit.
    bool install(bool open_library);
    // Time for the next look, given that nobody asked for one?
    bool due() const;

private:
    std::wstring extra_;
    HANDLE fetcher_ = nullptr;
    bool ready_ = false;
    ULONGLONG next_check_ = 0;
};

// The work of --fetch-update. Returns the exit code that Updater::poll() reads.
int fetch_update(bool test);
// The time since the user last touched mouse or keyboard.
ULONGLONG idle_ms();

}  // namespace cliplite::app
