#ifdef _WIN32
#include "util_start_guard.h"

#include "util_config.h"
#include "util_headless.h"
#include "util_live.h"
#include "util_paths.h"
#include "util_types.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace dxup::start_guard {

  namespace {

    constexpr uint64_t kGoodMs = 30000;
    constexpr uint32_t kGoodFrames = 300;
    constexpr int kFailedStarts = 2;

    // States of LiveBlock::startState, shared by the process's DXUP DLLs.
    enum : uint32_t { NotStarted = 0, Counted = 1, Good = 2 };

    std::wstring environment(const wchar_t* name) {
      wchar_t value[MAX_PATH * 2] = {};
      const DWORD length = GetEnvironmentVariableW(name, value, DWORD(std::size(value)));
      return length && length < std::size(value) ? std::wstring(value, length) : std::wstring();
    }

    // The record; empty: no guard (tests, which crash on purpose, have one
    // only when they name it).
    std::wstring recordPath() {
      std::wstring path = environment(L"DXUP_STARTS_FILE");
      if (!path.empty() || headless::enabled())
        return path;
      const std::wstring local = environment(L"LOCALAPPDATA");
      return local.empty() ? local : local + L"\\DXUP\\starts.cfg";
    }

    std::string utf8(const std::wstring& text) {
      std::string out(size_t(WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr)), '\0');
      if (!out.empty())
        WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), &out[0], int(out.size()), nullptr, nullptr);
      return out;
    }

    const std::string& executable() {
      static const std::string path = [] {
        wchar_t exe[MAX_PATH * 2] = {};
        const DWORD length = GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
        return length && length < std::size(exe) ? utf8(std::wstring(exe, length)) : std::string();
      }();
      return path;
    }

    // DXUP's DLLs next to this one, by size and time: every DLL of the
    // process names the same build, and an update is another one.
    const std::string& build() {
      static const std::string id = [] {
        uint64_t hash = 14695981039346656037ull;
        for (const wchar_t* dll : { L"d3d11.dll", L"dxgi.dll", L"d3d9.dll", L"d3d8.dll", L"ddraw.dll" }) {
          WIN32_FILE_ATTRIBUTE_DATA data = {};
          GetFileAttributesExW(dxupSiblingPathW(dll).c_str(), GetFileExInfoStandard, &data);
          for (const uint64_t part : { uint64_t(data.nFileSizeLow), (uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime })
            hash = (hash ^ part) * 1099511628211ull;
        }
        char text[24];
        std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
        return std::string(text);
      }();
      return id;
    }

    // ---- The record: blocks as in games.cfg ----

    struct Entry {
      std::string exe, build, time;
      int  failed = 0;
      bool native = false;
    };

    std::vector<Entry> read(const std::wstring& path) {
      std::vector<Entry> entries;
      const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
      if (file == INVALID_HANDLE_VALUE)
        return entries;
      std::string text(size_t((std::min)(GetFileSize(file, nullptr), DWORD(1) << 20)), '\0');
      DWORD size = 0;
      if (text.empty() || !ReadFile(file, &text[0], DWORD(text.size()), &size, nullptr))
        size = 0;
      CloseHandle(file);
      text.resize(size);
      const auto trim = [](const std::string& s) {
        const size_t first = s.find_first_not_of(" \t\r\xef\xbb\xbf");
        return first == std::string::npos ? std::string() : s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
      };
      for (size_t at = 0; at < text.size();) {
        const size_t end = (std::min)(text.find('\n', at), text.size());
        const std::string line = trim(text.substr(at, end - at));
        at = end + 1;
        if (line == "[game]") {
          entries.emplace_back();
          continue;
        }
        const size_t equals = line.find('=');
        if (equals == std::string::npos || entries.empty())
          continue;
        const std::string key = trim(line.substr(0, equals)), value = trim(line.substr(equals + 1));
        Entry& entry = entries.back();
        if (key == "exe") entry.exe = value;
        else if (key == "failed") entry.failed = std::atoi(value.c_str());
        else if (key == "native") entry.native = value == "true";
        else if (key == "build") entry.build = value;
        else if (key == "time") entry.time = value;
      }
      return entries;
    }

    void write(const std::wstring& path, const std::vector<Entry>& entries) {
      std::string text;
      for (const Entry& entry : entries) {
        text += "[game]\r\nexe = " + entry.exe + "\r\nfailed = " + std::to_string(entry.failed)
              + (entry.native ? "\r\nnative = true" : "") + "\r\nbuild = " + entry.build + "\r\ntime = " + entry.time + "\r\n\r\n";
      }
      CreateDirectoryW(path.substr(0, path.find_last_of(L"\\/")).c_str(), nullptr);
      // Beside it first: a crash while writing leaves the old one.
      const std::wstring fresh = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".new";
      const HANDLE file = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file == INVALID_HANDLE_VALUE)
        return;
      DWORD written = 0;
      const bool ok = WriteFile(file, text.data(), DWORD(text.size()), &written, nullptr) && written == text.size();
      CloseHandle(file);
      if (!ok || !MoveFileExW(fresh.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        DeleteFileW(fresh.c_str());
    }

    bool sameGame(const Entry& entry) { return _stricmp(entry.exe.c_str(), executable().c_str()) == 0; }

    // Changes this game's entry: change() gets it (empty when there is none)
    // and says whether it stays.
    template<typename Change>
    void update(Change&& change) {
      const std::wstring path = recordPath();
      if (path.empty() || executable().empty())
        return;
      // Two games starting at once; whoever waits too long goes without.
      const HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\DXUP.Starts");
      if (mutex && WaitForSingleObject(mutex, 500) == WAIT_TIMEOUT) {
        CloseHandle(mutex);
        return;
      }
      std::vector<Entry> entries = read(path), kept;
      Entry own;
      for (Entry& entry : entries) {
        if (sameGame(entry))
          own = entry;
        else
          kept.push_back(entry);
      }
      const bool had = kept.size() != entries.size();
      own.exe = executable();
      const bool stays = change(own);
      if (stays)
        kept.push_back(own);
      if (stays || had)
        write(path, kept);
      if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
      }
    }

    bool enabled() {
      static const bool on = UserOverrides::get().startGuard && !recordPath().empty();
      return on;
    }

    // A whole number from the environment (tests have no half a minute).
    uint64_t goodMs() {
      static const uint64_t ms = [] {
        const std::wstring text = environment(L"DXUP_START_GOOD_MS");
        return text.empty() ? kGoodMs : uint64_t(_wtoi(text.c_str()));
      }();
      return ms;
    }

  }

  bool stepAside() {
    static const bool aside = [] {
      if (!enabled())
        return false;
      for (const Entry& entry : read(recordPath())) {
        if (sameGame(entry) && entry.native && entry.build == build()) {
          logMessage(LogLevel::Warn, "start guard: the last %d starts of this game with DXUP crashed - Windows' own Direct3D runs it "
            "(DXUP Manager turns DXUP on again)", entry.failed);
          return true;
        }
      }
      return false;
    }();
    return aside;
  }

  void noteStart() {
    LiveBlock* block = liveBlock();
    if (!block || !enabled())
      return;
    uint32_t state = NotStarted;
    if (!block->startState.compare_exchange_strong(state, Counted))
      return;
    update([](Entry& entry) {
      if (entry.build != build())
        entry.failed = 0;
      entry.failed++;
      entry.native = entry.failed >= kFailedStarts;
      entry.build = build();
      SYSTEMTIME now;
      GetLocalTime(&now);
      char time[32];
      std::snprintf(time, sizeof(time), "%04u-%02u-%02u %02u:%02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
      entry.time = time;
      return true;
    });
  }

  static void good(LiveBlock* block) {
    uint32_t state = Counted;
    if (block->startState.compare_exchange_strong(state, Good))
      update([](Entry&) { return false; });
  }

  void notePresent() {
    // (Once per DLL that presents; nothing more after that.)
    static bool done = false;
    static uint32_t frames = 0;
    static uint64_t first = 0;
    if (done || ++frames % 16 != 1)
      return;
    LiveBlock* block = liveBlock();
    if (!block || block->startState.load(std::memory_order_relaxed) != Counted) {
      done = block && block->startState.load(std::memory_order_relaxed) == Good;
      return;
    }
    const uint64_t now = GetTickCount64();
    if (!first)
      first = now;
    if (frames >= (goodMs() < kGoodMs ? 16u : kGoodFrames) && now - first >= goodMs()) {
      done = true;
      good(block);
    }
  }

  void noteExit() {
    LiveBlock* block = liveBlock();
    if (block && block->startState.load(std::memory_order_relaxed) == Counted)
      good(block);
  }

  FARPROC systemFunction(const wchar_t* dll, const char* name) {
    wchar_t path[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (!length || length + 1 + wcslen(dll) >= MAX_PATH)
      return nullptr;
    wcscat_s(path, L"\\");
    wcscat_s(path, dll);
    const HMODULE module = LoadLibraryW(path);   // (stays loaded)
    return module ? GetProcAddress(module, name) : nullptr;
  }

}
#endif
