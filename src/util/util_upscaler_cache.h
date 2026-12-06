#pragma once

// What DXUP learnt about a game for its upscalers, next to the DLL in
// dxup_upscaler.txt, one line per entry: "<key> <values...>".
//   camera   <slot> <offset> <layout>   the camera matrix of DXUP's own TAA
//   auto     <profile fields>           the game's TAA pass (d3d11_taa_auto.h)
//   fullsize <width> <height>           the game sizes its rendering itself
// Before there were separate files (dxup_upscaler_inject.txt,
// dxup_upscaler_auto.txt, dxup_upscaler_fullsize.txt); they are still read
// when the entry is missing. Written entries replace their line.

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "util_paths.h"

namespace dxup::upscaler_cache {

  constexpr const char* kFile = "dxup_upscaler.txt";

  inline const char* legacyFile(const char* key) {
    if (!std::strcmp(key, "camera"))   return "dxup_upscaler_inject.txt";
    if (!std::strcmp(key, "auto"))     return "dxup_upscaler_auto.txt";
    if (!std::strcmp(key, "fullsize")) return "dxup_upscaler_fullsize.txt";
    return nullptr;
  }

  inline std::mutex& mutex() {
    static std::mutex m;
    return m;
  }

  inline std::vector<std::string> readLines(const char* name) {
    std::vector<std::string> lines;
    FILE* file = dxupOpenSibling(name, "r");
    if (!file)
      return lines;
    char line[1024];
    while (std::fgets(line, sizeof(line), file)) {
      std::string text = line;
      while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.pop_back();
      if (!text.empty())
        lines.push_back(text);
    }
    std::fclose(file);
    return lines;
  }

  // The entry's values (the rest of its line), true when it is there (also
  // from its old file: then the old file's first line; an empty old file
  // counts too).
  inline bool read(const char* key, std::string& values) {
    std::lock_guard<std::mutex> lock(mutex());
    const size_t length = std::strlen(key);
    for (const std::string& line : readLines(kFile)) {
      if (line.compare(0, length, key) == 0 && (line.size() == length || line[length] == ' ')) {
        values = line.size() > length ? line.substr(length + 1) : std::string();
        return true;
      }
    }
    if (const char* old = legacyFile(key)) {
      if (dxupSiblingExists(old)) {
        const auto lines = readLines(old);
        values = lines.empty() ? std::string() : lines[0];
        return true;
      }
    }
    return false;
  }

  inline bool has(const char* key) {
    std::string values;
    return read(key, values);
  }

  inline void write(const char* key, const std::string& values) {
    std::lock_guard<std::mutex> lock(mutex());
    const size_t length = std::strlen(key);
    std::vector<std::string> lines = readLines(kFile);
    const std::string entry = values.empty() ? std::string(key) : std::string(key) + " " + values;
    bool replaced = false;
    for (std::string& line : lines) {
      if (line.compare(0, length, key) == 0 && (line.size() == length || line[length] == ' ')) {
        line = entry;
        replaced = true;
      }
    }
    if (!replaced)
      lines.push_back(entry);
    FILE* file = dxupOpenSibling(kFile, "w");
    if (!file)
      return;
    for (const std::string& line : lines)
      std::fprintf(file, "%s\n", line.c_str());
    std::fclose(file);
  }

}
