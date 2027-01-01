#include "util_menu.h"
#include "util_menu_input.h"
#include "util_live.h"
#include "util_config.h"
#include "util_paths.h"
#include "util_topmost.h"

#ifdef _WIN32
#include <shlobj.h>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace dxup {

  // ---- the shared block ----------------------------------------------------

  LiveBlock* liveBlockOpen() {
    static LiveBlock* block = [] {
      char name[64];
      sprintf_s(name, kLiveBlockName, GetCurrentProcessId());
      // Never closed: the block lives as long as the process.
      HANDLE mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LiveBlock), name);
      if (!mapping)
        return static_cast<LiveBlock*>(nullptr);
      return static_cast<LiveBlock*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LiveBlock)));
    }();
    return block;
  }

  void liveSetInt(LiveSetting setting, int32_t value) {
    if (LiveBlock* block = liveBlock()) {
      block->values[uint32_t(setting)].store(uint32_t(value), std::memory_order_relaxed);
      block->setMask.fetch_or(1u << uint32_t(setting), std::memory_order_release);
      block->version.fetch_add(1, std::memory_order_release);
    }
  }

  void liveSetFloat(LiveSetting setting, float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    if (LiveBlock* block = liveBlock()) {
      block->values[uint32_t(setting)].store(bits, std::memory_order_relaxed);
      block->setMask.fetch_or(1u << uint32_t(setting), std::memory_order_release);
      block->version.fetch_add(1, std::memory_order_release);
    }
  }

  void liveReset() {
    if (LiveBlock* block = liveBlock()) {
      block->setMask.store(0, std::memory_order_release);
      block->version.fetch_add(1, std::memory_order_release);
    }
  }

  namespace {

    bool german() {
      return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    }

    const wchar_t* T(const wchar_t* de, const wchar_t* en) {
      static const bool isGerman = german();
      return isGerman ? de : en;
    }

    // ---- the lines -----------------------------------------------------------

    enum class Line { Upscaler, UpscalerSharpness, UpscalerQuality, FrameGeneration, Sharpen, MaxFrameRate,
                      Hdr, HdrPaperWhite, HdrPeak, FpsOverlay, Anisotropy, Save, Reset, Close, Count };

    constexpr int kLines = int(Line::Count);

    // The choices of a line with a value, as numbers.
    std::vector<float> choices(Line line) {
      switch (line) {
        case Line::Upscaler:        return { 0, 1, 2, 3, 4 };
        case Line::UpscalerQuality: return { 0, 1, 2, 3, 4 };
        case Line::FrameGeneration: return { 0, 1 };
        case Line::FpsOverlay:      return { 0, 1 };
        case Line::Hdr:             return { 0, 1 };
        case Line::HdrPaperWhite:   return { 0, 80, 100, 120, 150, 175, 200, 225, 250, 275, 300, 350, 400, 450, 500 };
        case Line::HdrPeak:         return { 0, 400, 500, 600, 700, 800, 900, 1000, 1200, 1400, 1600, 2000, 3000, 4000 };
        case Line::Anisotropy:      return { -1, 0, 2, 4, 8, 16 };
        case Line::MaxFrameRate:    return { 0, 30, 40, 50, 60, 72, 75, 90, 100, 120, 144, 165, 180, 240, 360 };
        case Line::UpscalerSharpness:
        case Line::Sharpen: {
          std::vector<float> values;
          for (int i = 0; i <= 10; i++)
            values.push_back(float(i) / 10.0f);
          return values;
        }
        default: return {};
      }
    }

    LiveSetting settingOf(Line line) {
      switch (line) {
        case Line::Upscaler:          return LiveSetting::Upscaler;
        case Line::UpscalerSharpness: return LiveSetting::UpscalerSharpness;
        case Line::UpscalerQuality:   return LiveSetting::UpscalerQuality;
        case Line::FrameGeneration:   return LiveSetting::FrameGeneration;
        case Line::Sharpen:           return LiveSetting::Sharpen;
        case Line::MaxFrameRate:      return LiveSetting::MaxFrameRate;
        case Line::FpsOverlay:        return LiveSetting::FpsOverlay;
        case Line::Hdr:               return LiveSetting::Hdr;
        case Line::HdrPaperWhite:     return LiveSetting::HdrPaperWhite;
        case Line::HdrPeak:           return LiveSetting::HdrPeak;
        case Line::Anisotropy:        return LiveSetting::Anisotropy;
        default:                      return LiveSetting::Count;
      }
    }

    bool isFloat(Line line) {
      return line == Line::UpscalerSharpness || line == Line::Sharpen || line == Line::MaxFrameRate
        || line == Line::HdrPaperWhite || line == Line::HdrPeak;
    }

    // The value the configuration gives.
    float configured(Line line) {
      const UserOverrides& overrides = UserOverrides::get();
      switch (line) {
        case Line::Upscaler:          return float(overrides.upscaler);
        case Line::UpscalerSharpness: return overrides.upscalerSharpness;
        case Line::UpscalerQuality:   return float(overrides.upscalerQuality);
        case Line::FrameGeneration:   return overrides.frameGeneration ? 1.0f : 0.0f;
        case Line::Sharpen:           return overrides.sharpen;
        case Line::MaxFrameRate:      return overrides.maxFrameRate;
        case Line::FpsOverlay:        return dxupSiblingExists("dxup_show_fps_overlay.txt") ? 1.0f : 0.0f;
        case Line::Anisotropy:        return float(overrides.samplerAnisotropy);
        case Line::Hdr:               return overrides.hdr ? 1.0f : 0.0f;
        case Line::HdrPaperWhite:     return overrides.hdrPaperWhite;
        case Line::HdrPeak:           return overrides.hdrPeak;
        default:                      return 0.0f;
      }
    }

    // The upscaler's state for the menu's status line (empty without one).
    // What is chosen but does not run, and why (empty: nothing).
    std::wstring unavailableStatus(const LiveBlock& block) {
      const uint32_t bits = block.unavailable.load(std::memory_order_relaxed);
      if (!bits)
        return std::wstring();
      const UserOverrides& overrides = UserOverrides::get();
      const int kind = liveInt(LiveSetting::Upscaler, int32_t(overrides.upscaler));
      std::wstring text;
      const auto say = [&](uint32_t bit, const wchar_t* name) {
        if (!(bits & (bit | (bit << 16))))
          return;
        if (!text.empty())
          text += L"  ·  ";
        text += name;
        text += bits & bit ? T(L": Dateien fehlen (DXUP Manager: „Dateien laden“)", L": files missing (DXUP Manager: \"Load files\")")
                           : T(L": läuft auf diesem PC nicht", L": does not run on this PC");
      };
      if (kind >= 1 && kind <= 3)
        say(1u << kind, kind == 1 ? L"DLSS" : kind == 2 ? L"FSR" : L"XeSS");
      if (overrides.frameGeneration)
        say(kFrameGenerationBit, T(L"Frame Generation", L"Frame generation"));
      return text;
    }

    std::wstring upscalerStatus(const LiveBlock& block) {
      if (const std::wstring missing = unavailableStatus(block); !missing.empty())
        return missing;
      const auto mode = UpscalerMode(block.upscalerMode.load(std::memory_order_relaxed));
      const wchar_t* state = nullptr;
      switch (mode) {
        case UpscalerMode::GameTaa:         state = T(L"TAA des Spiels ersetzt", L"the game's TAA replaced"); break;
        case UpscalerMode::LookingForScene: state = T(L"eigene Kantenglättung: suche die Szene", L"own anti-aliasing: looking for the scene"); break;
        case UpscalerMode::MeasuringCamera: state = T(L"eigene Kantenglättung: messe die Kamera", L"own anti-aliasing: measuring the camera"); break;
        case UpscalerMode::Own:             state = T(L"eigene Kantenglättung", L"own anti-aliasing"); break;
        case UpscalerMode::LookingForTaa:   state = T(L"suche das TAA des Spiels", L"looking for the game's TAA"); break;
        case UpscalerMode::GameTaaKept:     state = T(L"TAA des Spiels läuft (nicht ersetzbar)",
                                                      L"the game's TAA runs (cannot be replaced)"); break;
        default:                            return std::wstring();
      }
      std::wstring text = T(L"Upscaler: ", L"Upscaler: ");
      text += state;
      const uint32_t draws = block.upscalerSceneDraws.load(std::memory_order_relaxed);
      const uint32_t replayed = block.upscalerReplayed.load(std::memory_order_relaxed);
      wchar_t part[96];
      if (mode == UpscalerMode::Own && draws) {
        // In steps of 5 %: the line is drawn again only when it changes.
        const uint32_t share = (std::min)(100u, (replayed * 20 + draws / 2) / draws * 5);
        swprintf_s(part, T(L"  ·  Objektbewegung: %u %% der Draws", L"  ·  object motion: %u %% of the draws"), share);
        text += part;
      }
      const uint32_t render = block.upscalerRender.load(std::memory_order_relaxed);
      const uint32_t output = block.upscalerOutput.load(std::memory_order_relaxed);
      if ((mode == UpscalerMode::Own || mode == UpscalerMode::GameTaa) && render && output) {
        swprintf_s(part, L"  ·  %u×%u → %u×%u", render >> 16, render & 0xffff, output >> 16, output & 0xffff);
        text += part;
      }
      return text;
    }

    float current(Line line) {
      const LiveSetting setting = settingOf(line);
      return isFloat(line) ? liveFloat(setting, configured(line)) : float(liveInt(setting, int32_t(configured(line))));
    }

    void set(Line line, float value) {
      if (isFloat(line))
        liveSetFloat(settingOf(line), value);
      else
        liveSetInt(settingOf(line), int32_t(std::lround(value)));
    }

    // Takes effect only at the next start (the rest at once).
    bool nextStart(Line line) {
      LiveBlock* block = liveBlock();
      switch (line) {
        case Line::Anisotropy:
          return true;
        case Line::UpscalerQuality:
          return !block || !block->sceneScaleLive.load(std::memory_order_relaxed);
        case Line::Upscaler:
          // Without an upscaler at the start DXUP has not looked for the
          // game's anti-aliasing (nor set up its own).
          return UserOverrides::get().upscaler == 0;
        case Line::Hdr:
          // Without it (or dxgi.sdrGamma) at the start the buffers have 8 bits.
          return !UserOverrides::get().hdr && UserOverrides::get().sdrGamma <= 0.0f;
        case Line::FrameGeneration:
          return !block || !block->frameGenerationLive.load(std::memory_order_relaxed);
        case Line::Sharpen:
          return !block || !block->sharpenLive.load(std::memory_order_relaxed);
        default:
          return false;
      }
    }

    std::wstring number(float value, int decimals) {
      wchar_t text[32];
      swprintf_s(text, decimals ? L"%.1f" : L"%.0f", double(value));
      return text;
    }

    std::wstring valueText(Line line, float value) {
      const int v = int(std::lround(value));
      switch (line) {
        case Line::Upscaler:
          return v == 1 ? L"NVIDIA DLSS" : v == 2 ? L"AMD FSR" : v == 3 ? L"Intel XeSS" : v == 4 ? L"DXUP" : T(L"Aus", L"Off");
        case Line::UpscalerQuality: {
          static const wchar_t* de[] = { L"Nativ", L"Qualität", L"Ausgewogen", L"Leistung", L"Ultra-Leistung" };
          static const wchar_t* en[] = { L"Native", L"Quality", L"Balanced", L"Performance", L"Ultra performance" };
          return T(de[std::clamp(v, 0, 4)], en[std::clamp(v, 0, 4)]);
        }
        case Line::FrameGeneration: return !v ? T(L"Aus", L"Off") : UserOverrides::get().frameGenerationDlss ? L"NVIDIA DLSS" : L"AMD FSR";
        case Line::Hdr:
        case Line::FpsOverlay:      return v ? T(L"An", L"On") : T(L"Aus", L"Off");
        case Line::HdrPaperWhite:
        case Line::HdrPeak:
          return value < 1.0f ? T(L"Automatisch", L"Automatic") : number(value, 0) + L" nits";
        case Line::Anisotropy:
          return v < 0 ? T(L"Spiel", L"Game") : v == 0 ? T(L"Aus", L"Off") : number(value, 0) + L"x";
        case Line::MaxFrameRate:
          return value < 1.0f ? T(L"Aus", L"Off") : number(value, 0) + L" fps";
        case Line::UpscalerSharpness:
        case Line::Sharpen:
          return value <= 0.0f ? T(L"Aus", L"Off") : number(value, 1);
        default:
          return {};
      }
    }

    std::wstring labelOf(Line line) {
      switch (line) {
        case Line::Upscaler:          return T(L"Upscaler", L"Upscaler");
        case Line::UpscalerSharpness: return T(L"Upscaler-Schärfe", L"Upscaler sharpness");
        case Line::UpscalerQuality:   return T(L"Render-Auflösung", L"Render resolution");
        case Line::FrameGeneration:   return T(L"Frame Generation", L"Frame generation");
        case Line::Sharpen:           return T(L"Nachschärfen (RCAS)", L"Sharpening (RCAS)");
        case Line::MaxFrameRate:      return T(L"Bildraten-Limit", L"Frame rate limit");
        case Line::Hdr:               return T(L"HDR für SDR-Spiele", L"HDR for SDR games");
        case Line::HdrPaperWhite:     return T(L"HDR: Weiß", L"HDR: white");
        case Line::HdrPeak:           return T(L"HDR: hellste Stellen", L"HDR: brightest spots");
        case Line::FpsOverlay:        return T(L"FPS-Anzeige", L"FPS display");
        case Line::Anisotropy:        return T(L"Anisotrope Filterung", L"Anisotropic filtering");
        case Line::Save:              return T(L"Speichern (auch für die nächsten Starts)", L"Save (for the next starts too)");
        case Line::Reset:             return T(L"Zurücksetzen", L"Reset");
        case Line::Close:             return T(L"Schließen", L"Close");
        default:                      return {};
      }
    }

    // The next choice up or down from the current value (a value that is
    // none of the choices goes to its neighbour).
    float step(Line line, int direction) {
      const std::vector<float> values = choices(line);
      const float now = current(line);
      if (direction > 0) {
        for (float value : values)
          if (value > now + 1e-4f)
            return value;
        return values.back();
      }
      for (auto it = values.rbegin(); it != values.rend(); ++it)
        if (*it < now - 1e-4f)
          return *it;
      return values.front();
    }

    // ---- notes ---------------------------------------------------------------

    enum Note : uint32_t { NoteNone, NoteSaved, NoteSaveFailed, NoteReset };

    void showNote(Note note) {
      if (LiveBlock* block = liveBlock()) {
        block->note.store(note, std::memory_order_relaxed);
        block->noteUntil.store(GetTickCount64() + 2500, std::memory_order_relaxed);
        block->version.fetch_add(1, std::memory_order_release);
      }
    }

    // ---- saving --------------------------------------------------------------

    std::string narrowUtf8(const std::wstring& text) {
      if (text.empty())
        return {};
      const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
      std::string out(size_t(size), '\0');
      WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), &out[0], size, nullptr, nullptr);
      return out;
    }

    std::string lowerAscii(std::string text) {
      for (char& c : text)
        if (c >= 'A' && c <= 'Z')
          c = char(c - 'A' + 'a');
      return text;
    }

    std::string trimmed(const std::string& text) {
      const size_t first = text.find_first_not_of(" \t\r\n");
      if (first == std::string::npos)
        return {};
      return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
    }

    // The keys and values the menu set, as dxup.conf has them.
    std::vector<std::pair<std::string, std::string>> changedSettings() {
      std::vector<std::pair<std::string, std::string>> settings;
      char text[32];
      for (int i = 0; i < kLines; i++) {
        const Line line = Line(i);
        const LiveSetting setting = settingOf(line);
        if (setting == LiveSetting::Count || setting == LiveSetting::FpsOverlay || !liveIsSet(setting))
          continue;
        const float value = current(line);
        const int v = int(std::lround(value));
        switch (line) {
          case Line::Upscaler:
            settings.emplace_back("d3d11.upscaler", v == 1 ? "dlss" : v == 2 ? "fsr" : v == 3 ? "xess" : v == 4 ? "dxup" : "off");
            break;
          case Line::UpscalerQuality: {
            static const char* names[] = { "native", "quality", "balanced", "performance", "ultra" };
            settings.emplace_back("d3d11.upscalerQuality", names[std::clamp(v, 0, 4)]);
            break;
          }
          case Line::FrameGeneration:
            settings.emplace_back("dxgi.frameGeneration", !v ? "off" : UserOverrides::get().frameGenerationDlss ? "dlss" : "fsr");
            break;
          case Line::Anisotropy:
            settings.emplace_back("d3d11.samplerAnisotropy", std::to_string(v));
            break;
          case Line::UpscalerSharpness:
            snprintf(text, sizeof(text), "%.2f", double(value));
            settings.emplace_back("d3d11.upscalerSharpness", text);
            break;
          case Line::Sharpen:
            snprintf(text, sizeof(text), "%.2f", double(value));
            settings.emplace_back("dxgi.sharpen", text);
            break;
          case Line::MaxFrameRate:
            snprintf(text, sizeof(text), "%g", double(value));
            settings.emplace_back("dxgi.maxFrameRate", text);
            break;
          case Line::Hdr:
            settings.emplace_back("dxgi.hdr", value != 0.0f ? "true" : "false");
            break;
          case Line::HdrPaperWhite:
          case Line::HdrPeak:
            snprintf(text, sizeof(text), "%g", double(value));
            settings.emplace_back(line == Line::HdrPeak ? "dxgi.hdrPeak" : "dxgi.hdrPaperWhite", value < 1.0f ? "auto" : text);
            break;
          default:
            break;
        }
      }
      return settings;
    }

    // The game's block in games.user.cfg gets the menu's values (its other
    // lines stay); the other games' blocks stay as they are.
    bool saveSettings() {
      const std::wstring path = userGamesFile();
      if (path.empty())
        return false;
      const std::wstring folder = path.substr(0, path.find_last_of(L'\\'));
      SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
      const std::string dir = narrowUtf8(dxupModuleFolderW().substr(0, dxupModuleFolderW().size() - 1));
      std::wstring exePath(MAX_PATH * 4, L'\0');
      exePath.resize(GetModuleFileNameW(nullptr, &exePath[0], DWORD(exePath.size())));
      const std::string exe = narrowUtf8(exePath.substr(exePath.find_last_of(L"\\/") + 1));

      struct Block { std::vector<std::string> lines; std::string dir, exe; };
      std::vector<Block> blocks;
      std::vector<std::string> head;
      {
        std::ifstream in(path, std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
          if (!line.empty() && line.back() == '\r')
            line.pop_back();
          const std::string t = trimmed(line);
          if (lowerAscii(t) == "[game]") {
            blocks.emplace_back();
            continue;
          }
          if (blocks.empty()) {
            head.push_back(line);
            continue;
          }
          const size_t equals = t.find('=');
          if (equals != std::string::npos && t[0] != '#') {
            const std::string key = lowerAscii(trimmed(t.substr(0, equals)));
            if (key == "dir") { blocks.back().dir = trimmed(t.substr(equals + 1)); continue; }
            if (key == "exe") { blocks.back().exe = trimmed(t.substr(equals + 1)); continue; }
          }
          if (!t.empty())
            blocks.back().lines.push_back(t);
        }
      }
      Block* mine = nullptr;
      for (Block& block : blocks)
        if (lowerAscii(block.dir) == lowerAscii(dir) && lowerAscii(block.exe) == lowerAscii(exe))
          mine = &block;
      if (!mine) {
        blocks.emplace_back();
        mine = &blocks.back();
        mine->dir = dir;
        mine->exe = exe;
      }
      for (const auto& setting : changedSettings()) {
        bool replaced = false;
        for (std::string& line : mine->lines) {
          const size_t equals = line.find('=');
          if (equals != std::string::npos && lowerAscii(trimmed(line.substr(0, equals))) == lowerAscii(setting.first)) {
            line = setting.first + " = " + setting.second;
            replaced = true;
          }
        }
        if (!replaced)
          mine->lines.push_back(setting.first + " = " + setting.second);
      }
      if (head.empty()) {
        head.push_back("# Settings saved in DXUP's in-game menu. DXUP reads them after games.cfg;");
        head.push_back("# the DXUP Manager takes them over into games.cfg.");
      }
      std::ostringstream out;
      for (const std::string& line : head)
        out << line << "\r\n";
      for (const Block& block : blocks) {
        out << "\r\n[game]\r\ndir = " << block.dir << "\r\nexe = " << block.exe << "\r\n";
        for (const std::string& line : block.lines)
          out << line << "\r\n";
      }
      const std::wstring temp = path + L".tmp";
      {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        if (!file)
          return false;
        const std::string text = out.str();
        file.write(text.data(), std::streamsize(text.size()));
        if (!file)
          return false;
      }
      return MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    }

    // ---- input ---------------------------------------------------------------

    UINT g_menuModifiers = 0, g_menuKey = 0;
    HHOOK g_hook = nullptr;
    HWND g_window = nullptr;      // the swap chain's
    // The menu's keys (menu_input::kKeys), of the menu's thread only (the
    // hook's calls come through it too): those whose press the hook kept
    // from the system, and what polling saw.
    bool g_swallowed[menu_input::kKeyCount] = {};
    struct PolledKey { bool down = false; uint64_t repeatAt = 0; };
    PolledKey g_polled[menu_input::kKeyCount];

    bool gameIsForeground() {
      DWORD process = 0;
      GetWindowThreadProcessId(GetForegroundWindow(), &process);
      return process == GetCurrentProcessId();
    }

    void setOpen(bool open) {
      if (LiveBlock* block = liveBlock()) {
        block->menuOpen.store(open ? 1u : 0u, std::memory_order_relaxed);
        block->version.fetch_add(1, std::memory_order_release);
      }
    }

    bool isOpen() {
      LiveBlock* block = liveBlock();
      return block && block->menuOpen.load(std::memory_order_relaxed);
    }

    void act(DWORD key) {
      LiveBlock* block = liveBlock();
      if (!block)
        return;
      int cursor = std::clamp(int(block->cursor.load(std::memory_order_relaxed)), 0, kLines - 1);
      const Line line = Line(cursor);
      switch (key) {
        case VK_UP:   cursor = (cursor + kLines - 1) % kLines; break;
        case VK_DOWN: cursor = (cursor + 1) % kLines; break;
        case VK_LEFT:
        case VK_RIGHT:
          if (settingOf(line) != LiveSetting::Count)
            set(line, step(line, key == VK_RIGHT ? 1 : -1));
          break;
        case VK_RETURN:
        case VK_SPACE:
          if (line == Line::Save) {
            showNote(saveSettings() ? NoteSaved : NoteSaveFailed);
          } else if (line == Line::Reset) {
            liveReset();
            showNote(NoteReset);
          } else if (line == Line::Close) {
            setOpen(false);
          } else if (settingOf(line) != LiveSetting::Count) {
            // Round: after the last choice the first.
            const float next = step(line, 1);
            set(line, std::fabs(next - current(line)) < 1e-4f ? choices(line).front() : next);
          }
          break;
        case VK_ESCAPE:
        case VK_BACK:
          setOpen(false);
          break;
        default:
          return;
      }
      block->cursor.store(cursor, std::memory_order_relaxed);
      block->version.fetch_add(1, std::memory_order_release);
    }

    // While the menu is open: its keys go to the menu, not to the game
    // (also not as raw input). Only cheap work here (Windows drops slow hooks).
    // Not called in every game: see pollKeys and util_menu_input.h.
    LRESULT CALLBACK keyboardHook(int code, WPARAM message, LPARAM data) {
      if (code == HC_ACTION && gameIsForeground()) {
        const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
        const int index = menu_input::keyIndex(key->vkCode);
        if (index >= 0) {
          if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
            g_swallowed[index] = true;
            if (isOpen())
              act(key->vkCode);
            return 1;
          }
          // The release of a press the game saw goes to the game.
          if (g_swallowed[index]) {
            g_swallowed[index] = false;
            return 1;
          }
        }
      }
      return CallNextHookEx(nullptr, code, message, data);
    }

    bool down(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }

    bool menuKeyDown() {
      if (!g_menuKey || !down(int(g_menuKey)))
        return false;
      return bool(g_menuModifiers & MOD_CONTROL) == down(VK_CONTROL)
          && bool(g_menuModifiers & MOD_ALT) == down(VK_MENU)
          && bool(g_menuModifiers & MOD_SHIFT) == down(VK_SHIFT);
    }

    // The menu's keys by polling, as the menu key: presses the hook did not
    // get (one it got never shows in GetAsyncKeyState). With key repeat.
    void pollKeys(bool foreground) {
      const uint64_t now = GetTickCount64();
      for (int i = 0; i < menu_input::kKeyCount; i++) {
        PolledKey& key = g_polled[i];
        const bool isDown = foreground && down(int(menu_input::kKeys[i]));
        if (isDown && !key.down) {
          key.repeatAt = now + 400;
          if (isOpen())
            act(menu_input::kKeys[i]);
        } else if (isDown && now >= key.repeatAt && i < 4) {   // the arrows
          key.repeatAt = now + 60;
          if (isOpen())
            act(menu_input::kKeys[i]);
        }
        key.down = isDown;
      }
    }

    bool menuKeysHeld() {
      for (int i = 0; i < menu_input::kKeyCount; i++)
        if (g_swallowed[i] || g_polled[i].down)
          return true;
      return false;
    }

    // Polls the menu key (no hook, no global hotkey while the menu is
    // closed) and holds the hooks while it is open, and after it until its
    // keys are released (the Esc that closed it is not the game's).
    DWORD WINAPI menuThread(void*) {
      bool wasDown = false, wasForeground = false, active = false;
      uint64_t closedAt = 0;
      for (;;) {
        const bool foreground = gameIsForeground();
        const bool keyDown = foreground && menuKeyDown();
        if (keyDown && !wasDown)
          setOpen(!isOpen());
        wasDown = keyDown;
        // Another program in front: the menu closes (its keys are the
        // other program's again).
        if (isOpen() && wasForeground && !foreground)
          setOpen(false);
        wasForeground = foreground;
        if (isOpen() && !active) {
          active = true;
          // Keys held already are the game's until pressed again.
          for (int i = 0; i < menu_input::kKeyCount; i++) {
            g_swallowed[i] = false;
            g_polled[i].down = down(int(menu_input::kKeys[i]));
            g_polled[i].repeatAt = UINT64_MAX;
          }
          menu_input::start(g_window);
          g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHook, GetModuleHandleW(nullptr), 0);
        }
        if (active) {
          pollKeys(foreground);
          const uint64_t now = GetTickCount64();
          if (isOpen())
            closedAt = now;
          // (A release may get lost, with the session locked: 2 seconds.)
          else if (!foreground || !menuKeysHeld() || now - closedAt > 2000) {
            active = false;
            menu_input::stop();
            if (g_hook)
              UnhookWindowsHookEx(g_hook);
            g_hook = nullptr;
          }
        }
        // The hook's calls come through this thread's messages.
        MsgWaitForMultipleObjects(0, nullptr, FALSE, active ? 10 : 30, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
      }
    }

  }

  std::wstring userGamesFile() {
    // DXUP_USER_GAMES_FILE: another file (tests).
    wchar_t env[MAX_PATH * 2] = {};
    const DWORD envLength = GetEnvironmentVariableW(L"DXUP_USER_GAMES_FILE", env, DWORD(std::size(env)));
    if (envLength && envLength < std::size(env))
      return env;
    wchar_t* folder = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder)) && folder)
      path = std::wstring(folder) + L"\\DXUP\\games.user.cfg";
    CoTaskMemFree(folder);
    return path;
  }

  void startMenu(HWND window) {
    const UserOverrides& overrides = UserOverrides::get();
    LiveBlock* block = liveBlock();
    if (!overrides.menu || !window || !block)
      return;
    // One thread per process, whichever DLL comes first.
    uint32_t expected = 0;
    if (!block->inputOwner.compare_exchange_strong(expected, 1))
      return;
    if (!parseHotkey(overrides.menuKey.c_str(), g_menuModifiers, g_menuKey)) {
      g_menuModifiers = 0;
      g_menuKey = VK_HOME;
    }
    g_window = window;
    // The thread runs code of this DLL: it stays loaded.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
      reinterpret_cast<LPCWSTR>(&startMenu), &self);
    HANDLE thread = CreateThread(nullptr, 64 * 1024, menuThread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread) {
      SetThreadDescription(thread, L"DXUP menu");
      CloseHandle(thread);
    }
  }

  uint32_t menuVersion() {
    LiveBlock* block = liveBlock();
    return block ? block->version.load(std::memory_order_acquire) : 0;
  }

  bool menuView(MenuView& view) {
    LiveBlock* block = liveBlock();
    if (!block)
      return false;
    view = MenuView();
    view.open = block->menuOpen.load(std::memory_order_relaxed) != 0;
    const uint32_t note = block->note.load(std::memory_order_relaxed);
    if (note != NoteNone && GetTickCount64() < block->noteUntil.load(std::memory_order_relaxed)) {
      view.note = note == NoteSaved ? T(L"Gespeichert: gilt auch bei den nächsten Starts", L"Saved: for the next starts too")
                : note == NoteReset ? T(L"Zurückgesetzt auf die Einstellungen des Managers", L"Reset to the manager's settings")
                : T(L"Speichern fehlgeschlagen", L"Saving failed");
    }
    if (!view.open)
      return !view.note.empty();
    view.cursor = std::clamp(int(block->cursor.load(std::memory_order_relaxed)), 0, kLines - 1);
    view.title = L"DXUP";
    view.status = upscalerStatus(*block);
    view.footer = T(L"Pfeile: wählen und ändern   Enter: ausführen   Esc: schließen",
                    L"Arrows: choose and change   Enter: act   Esc: close");
    for (int i = 0; i < kLines; i++) {
      const Line line = Line(i);
      MenuLine entry;
      entry.label = labelOf(line);
      if (settingOf(line) == LiveSetting::Count) {
        entry.action = true;
      } else {
        const float value = current(line);
        entry.value = valueText(line, value);
        if (nextStart(line) && std::fabs(value - configured(line)) > 1e-4f)
          entry.note = T(L"beim nächsten Start", L"at the next start");
      }
      view.lines.push_back(entry);
    }
    return true;
  }

}
#endif
