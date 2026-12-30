#include "cliplite/app/updater.h"

#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <vector>

#include "cliplite/log.h"
#include "cliplite/util/version.h"
#include "cliplite/util/win_utf8.h"
#include "version.h"

namespace cliplite::app {

namespace {

using util::utf8_to_wide;
using util::wide_to_utf8;

constexpr wchar_t kReleases[] = L"https://github.com/ConnorSawaya/ClipLite/releases";
constexpr ULONGLONG kFirstCheckMs = 60'000;
constexpr ULONGLONG kCheckMs = 3600'000;
constexpr ULONGLONG kRetryMs = 30 * 60'000;
constexpr size_t kMostBytes = 64 * 1024 * 1024;
constexpr int kReady = 0, kNothingNewer = 3, kFailed = 4;

std::wstring own_path() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n < path.size()) {
            path.resize(n);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

// "...\ClipLite.exe" -> "...\ClipLite.<what>"
std::wstring beside(const wchar_t* what) {
    const std::wstring path = own_path();
    return path.substr(0, path.find_last_of(L'.') + 1) + what;
}

// Starts a ClipLite.exe and returns its process, or null.
HANDLE run(const std::wstring& exe, const std::wstring& args, DWORD flags) {
    std::wstring line = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    // Without this, Windows shows a message box about a program that can't run here
    // and we would wait until somebody closes it.
    DWORD before = 0;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &before);
    const BOOL started = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, FALSE,
                                        flags | CREATE_DEFAULT_ERROR_MODE, nullptr, nullptr, &si, &pi);
    const DWORD error = GetLastError();
    SetThreadErrorMode(before, nullptr);
    if (!started) {
        SetLastError(error);
        return nullptr;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// ---------------------------------------------------------------------------
// Network
// ---------------------------------------------------------------------------

struct InternetCloser {
    void operator()(void* h) const { WinHttpCloseHandle(h); }
};
using Internet = std::unique_ptr<void, InternetCloser>;
using Receive = std::function<bool(const uint8_t*, DWORD)>;

// Gets `url`. With `location` it does not follow a redirect but tells where it leads.
bool get(HINTERNET session, const std::wstring& url, std::wstring* location, const Receive& receive) {
    URL_COMPONENTS parts{sizeof(parts)};
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) return false;
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    const std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength + parts.dwExtraInfoLength);
    const Internet connection(WinHttpConnect(session, host.c_str(), parts.nPort, 0));
    if (!connection) return false;
    const Internet request(WinHttpOpenRequest(
        connection.get(), L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
    if (!request) return false;
    if (location) {
        DWORD off = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof(off));
    }
    if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) {
        return false;
    }
    DWORD status = 0;
    DWORD size = sizeof(status);
    WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        nullptr, &status, &size, nullptr);
    if (location) {
        wchar_t text[1024]{};
        size = sizeof(text);
        if (status < 300 || status > 399 ||
            !WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_LOCATION, nullptr, text, &size, nullptr))
            return false;
        *location = text;
        return true;
    }
    if (status != 200) return false;
    std::vector<uint8_t> part(64 * 1024);
    size_t total = 0;
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(request.get(), part.data(), static_cast<DWORD>(part.size()), &got))
            return false;
        if (got == 0) return true;
        total += got;
        if (total > kMostBytes || !receive(part.data(), got)) return false;
    }
}

class Sha256 {
public:
    Sha256() {
        BCryptOpenAlgorithmProvider(&provider_, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        if (provider_) BCryptCreateHash(provider_, &hash_, nullptr, 0, nullptr, 0, 0);
    }
    ~Sha256() {
        if (hash_) BCryptDestroyHash(hash_);
        if (provider_) BCryptCloseAlgorithmProvider(provider_, 0);
    }
    bool add(const uint8_t* data, DWORD size) {
        return hash_ && BCryptHashData(hash_, const_cast<PUCHAR>(data), size, 0) >= 0;
    }
    std::string finish() {
        uint8_t digest[32]{};
        if (!hash_ || BCryptFinishHash(hash_, digest, sizeof(digest), 0) < 0) return {};
        std::string text;
        for (const uint8_t b : digest) {
            text += "0123456789abcdef"[b >> 4];
            text += "0123456789abcdef"[b & 15];
        }
        return text;
    }

private:
    BCRYPT_ALG_HANDLE provider_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

}  // namespace

int fetch_update(bool test) {
    std::wstring releases = kReleases;
    if (test) {
        wchar_t other[512]{};
        const DWORD n = GetEnvironmentVariableW(L"CLIPLITE_UPDATE_URL", other, ARRAYSIZE(other));
        if (n > 0 && n < ARRAYSIZE(other)) releases = other;
    }
    const auto failed = [](const std::string& what) {
        CL_WARN("Update", what + " (error " + std::to_string(GetLastError()) + ")");
        return kFailed;
    };

    const Internet session(WinHttpOpen(L"ClipLite", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return failed("no network");
    WinHttpSetTimeouts(session.get(), 15'000, 15'000, 30'000, 30'000);

    // ".../releases/latest" leads to ".../releases/tag/v1.2.3".
    std::wstring target;
    if (!get(session.get(), releases + L"/latest", &target, {}))
        return failed("could not ask for the newest version");
    const std::string tag = wide_to_utf8(target.substr(target.find_last_of(L'/') + 1));
    const auto newest = util::parse_version(tag);
    if (!newest) return failed("\"" + tag + "\" is not a version");
    if (*newest <= *util::parse_version(CLIPLITE_VERSION)) {
        CL_INFO("Update", "up to date (newest is " + tag + ")");
        return kNothingNewer;
    }

    const std::wstring from = releases + L"/download/" + utf8_to_wide(tag) + L"/ClipLite.exe";
    std::string expected;
    if (!get(session.get(), from + L".sha256", nullptr, [&](const uint8_t* data, DWORD size) {
            expected.append(reinterpret_cast<const char*>(data), size);
            return expected.size() < 4096;
        })) {
        return failed("could not get the checksum");
    }
    expected = expected.substr(0, 64);
    std::transform(expected.begin(), expected.end(), expected.begin(),
                   [](char c) { return c >= 'A' && c <= 'F' ? static_cast<char>(c + 32) : c; });

    const std::wstring part = beside(L"download");
    const HANDLE file = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return failed("could not write beside the program");
    Sha256 sum;
    const bool got = get(session.get(), from, nullptr, [&](const uint8_t* data, DWORD size) {
        DWORD done = 0;
        return sum.add(data, size) && WriteFile(file, data, size, &done, nullptr) && done == size;
    });
    CloseHandle(file);
    if (!got || sum.finish() != expected) {
        DeleteFileW(part.c_str());
        return failed(got ? "the download is damaged" : "the download broke off");
    }
    if (!MoveFileExW(part.c_str(), beside(L"new.exe").c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(part.c_str());
        return failed("could not put the download in place");
    }
    CL_INFO("Update", tag + " is ready to be installed");
    return kReady;
}

Updater::~Updater() {
    if (fetcher_) CloseHandle(fetcher_);
}

void Updater::start(const std::wstring& extra) {
    extra_ = extra;
    next_check_ = GetTickCount64() + (extra.empty() ? kFirstCheckMs : 3000);  // tests are in a hurry
    DeleteFileW(beside(L"old.exe").c_str());
    DeleteFileW(beside(L"download").c_str());
    // Downloaded, but the PC was switched off before there was a quiet moment.
    ready_ = GetFileAttributesW(beside(L"new.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool Updater::due() const { return !fetcher_ && !ready_ && GetTickCount64() >= next_check_; }

void Updater::check() {
    if (fetcher_) return;
    fetcher_ = run(own_path(), L"--fetch-update" + extra_,
                   CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS);
    next_check_ = GetTickCount64() + kRetryMs;
}

Updater::News Updater::poll() {
    if (!fetcher_ || WaitForSingleObject(fetcher_, 0) != WAIT_OBJECT_0) return News::kNone;
    DWORD code = kFailed;
    GetExitCodeProcess(fetcher_, &code);
    CloseHandle(fetcher_);
    fetcher_ = nullptr;
    if (code == kReady) ready_ = true;
    if (code == kReady || code == kNothingNewer) next_check_ = GetTickCount64() + kCheckMs;
    return code == kReady ? News::kReady : code == kNothingNewer ? News::kUpToDate : News::kFailed;
}

bool Updater::install(bool open_library) {
    ready_ = false;  // whatever happens, not again and again
    const std::wstring exe = own_path();
    const std::wstring fresh = beside(L"new.exe");
    const std::wstring old = beside(L"old.exe");
    const auto give_up = [&](const std::string& why) {
        CL_WARN("Update", "not installed: " + why + " (error " + std::to_string(GetLastError()) + ")");
        DeleteFileW(fresh.c_str());
        return false;
    };

    // It has to run on this PC at all, and be newer than this one.
    const HANDLE trial = run(fresh, L"--newer-than " + utf8_to_wide(CLIPLITE_VERSION), CREATE_NO_WINDOW);
    DWORD code = 1;
    if (trial) {
        if (WaitForSingleObject(trial, 10'000) == WAIT_OBJECT_0) GetExitCodeProcess(trial, &code);
        else TerminateProcess(trial, 1);
        CloseHandle(trial);
    }
    if (code != 0) return give_up("it does not run here or is not newer");

    // A program that is running can be renamed, but not overwritten.
    DeleteFileW(old.c_str());
    if (!MoveFileExW(exe.c_str(), old.c_str(), 0)) return give_up("the program can't be renamed");
    if (MoveFileExW(fresh.c_str(), exe.c_str(), 0)) {
        const HANDLE next = run(exe, L"--after-update " + std::to_wstring(GetCurrentProcessId()) + extra_ +
                                    (open_library ? L" --open" : L""), 0);
        if (next) {
            CloseHandle(next);
            CL_INFO("Update", "installed, handing over to the new version");
            return true;
        }
        MoveFileExW(exe.c_str(), fresh.c_str(), 0);
    }
    MoveFileExW(old.c_str(), exe.c_str(), 0);
    return give_up("the new version could not be started");
}

ULONGLONG idle_ms() {
    LASTINPUTINFO info{sizeof(info)};
    return GetLastInputInfo(&info) ? GetTickCount() - info.dwTime : 0;
}

}  // namespace cliplite::app
