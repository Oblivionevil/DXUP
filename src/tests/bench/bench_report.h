// The benchmark results file: one JSON object per line, so a run interrupted by
// a crash still leaves every metric measured before it, and two runs (Windows'
// Direct3D 11 and DXUP) append into files that a tool can diff.
//
// Schema dxup-bench/1, three kinds of line:
//   run     what the numbers describe: implementation, adapter, vendor, driver,
//           commit, build type. Cells the comparison tool keys on.
//   metric  one measured quantity: its id, unit, samples and statistics, and
//           the policy a comparison applies (dir, tolPct, floor, frames).
//   note    free-form key/value: a capability probe, a config setting, a
//           reason a suite was skipped.
//
// bench_compare.py reads this format; changing a field name here is a schema
// change and needs the version bumped in both files.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>

#include "bench_stats.h"

namespace bench {

  // How a comparison treats one metric.
  struct MetricPolicy {
    // false for throughput-style metrics (operations per second): a drop is a
    // regression.
    bool lowerIsBetter = true;
    // A regression has to exceed this share of the baseline to fail the run.
    // Widened per metric where a measurement legitimately moves (allocation
    // addresses, driver heuristics), never narrowed below the noise floor the
    // calibration suite measures.
    double tolerancePct = 3.0;
    // Below this absolute difference nothing counts, whatever the percentage
    // (a 40% "regression" on 200 ns is noise).
    double floor = 0.0;
    // A frame-time series: the comparison then also gates worst1Pct (the 1%
    // low), so no change may trade a better average for worse stutter.
    bool frames = false;
  };

  struct AdapterInfo {
    std::string implementation = "unknown";   // "native" or "dxup"
    std::string adapter = "unknown";
    std::string vendor = "unknown";           // "nvidia", "amd", "intel", "other"
    std::string driver = "unknown";
    std::string commit = "unknown";
    std::string buildType = "unknown";
    std::string cpu = "unknown";
    std::string os = "unknown";
    std::string started;                      // ISO 8601, filled by open()
    unsigned vendorId = 0;
    unsigned deviceId = 0;
    std::uint64_t memoryBytes = 0;
  };

  namespace detail {

    inline std::string jsonEscape(const std::string& text) {
      std::string out;
      out.reserve(text.size() + 8);
      for (char c : text) {
        switch (c) {
          case '"': out += "\\\""; break;
          case '\\': out += "\\\\"; break;
          case '\n': out += "\\n"; break;
          case '\r': out += "\\r"; break;
          case '\t': out += "\\t"; break;
          default:
            if (static_cast<unsigned char>(c) < 0x20) {
              char buffer[8] = {};
              std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
              out += buffer;
            } else {
              out += c;
            }
        }
      }
      return out;
    }

    inline std::string number(double value) {
      if (!(value == value) || value > 1e300 || value < -1e300)
        return "null";
      char buffer[40] = {};
      std::snprintf(buffer, sizeof(buffer), "%.10g", value);
      return buffer;
    }

    // YYYY-MM-DDTHH:MM:SSZ, UTC: the comparison tool groups runs by time to
    // reject a baseline recorded on another machine or another day's clocks.
    inline std::string nowIso8601() {
      SYSTEMTIME t = {};
      GetSystemTime(&t);
      char buffer[32] = {};
      std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02uT%02u:%02u:%02uZ",
        static_cast<unsigned>(t.wYear), static_cast<unsigned>(t.wMonth), static_cast<unsigned>(t.wDay),
        static_cast<unsigned>(t.wHour), static_cast<unsigned>(t.wMinute), static_cast<unsigned>(t.wSecond));
      return buffer;
    }

  } // namespace detail

  // Appends to a results file. One recorder per run; every suite writes through
  // it so all numbers of a run share one `run` line.
  class Recorder {
  public:
    ~Recorder() { close(); }

    bool open(const std::string& path, AdapterInfo info) {
      m_file = std::fopen(path.c_str(), "ab");
      if (!m_file)
        return false;
      m_info = std::move(info);
      if (m_info.started.empty())
        m_info.started = detail::nowIso8601();
      writeRunLine();
      return true;
    }

    bool isOpen() const { return m_file != nullptr; }

    void close() {
      if (m_file) {
        std::fclose(m_file);
        m_file = nullptr;
      }
    }

    // A measured quantity: its statistics, and the policy a comparison applies.
    void metric(const std::string& suite, const std::string& id, const std::string& unit,
                const Summary& summary, const MetricPolicy& policy) {
      if (!m_file)
        return;
      std::fprintf(m_file,
        "{\"schema\":\"dxup-bench/1\",\"kind\":\"metric\",\"suite\":\"%s\",\"id\":\"%s\",\"unit\":\"%s\","
        "\"dir\":\"%s\",\"tolPct\":%s,\"floor\":%s,\"frames\":%s,\"hitchFactor\":%s,"
        "\"count\":%zu,\"min\":%s,\"max\":%s,\"mean\":%s,\"median\":%s,\"p95\":%s,\"p99\":%s,"
        "\"worst1Pct\":%s,\"stddev\":%s,\"spreadPct\":%s,\"hitches\":%zu,\"hitchesPer1000\":%s}\n",
        detail::jsonEscape(suite).c_str(), detail::jsonEscape(id).c_str(), detail::jsonEscape(unit).c_str(),
        policy.lowerIsBetter ? "lower" : "higher",
        detail::number(policy.tolerancePct).c_str(), detail::number(policy.floor).c_str(),
        policy.frames ? "true" : "false",
        detail::number(summary.hitchFactor).c_str(),
        summary.count,
        detail::number(summary.min).c_str(), detail::number(summary.max).c_str(),
        detail::number(summary.mean).c_str(), detail::number(summary.median).c_str(),
        detail::number(summary.p95).c_str(), detail::number(summary.p99).c_str(),
        detail::number(summary.worst1Pct).c_str(), detail::number(summary.stddev).c_str(),
        detail::number(summary.spreadPct).c_str(),
        summary.hitches, detail::number(summary.hitchesPer1000).c_str());
      std::fflush(m_file);
    }

    void note(const std::string& key, const std::string& value) {
      if (!m_file)
        return;
      std::fprintf(m_file,
        "{\"schema\":\"dxup-bench/1\",\"kind\":\"note\",\"key\":\"%s\",\"value\":\"%s\"}\n",
        detail::jsonEscape(key).c_str(), detail::jsonEscape(value).c_str());
      std::fflush(m_file);
    }

    void noteNumber(const std::string& key, double value) {
      if (!m_file)
        return;
      std::fprintf(m_file,
        "{\"schema\":\"dxup-bench/1\",\"kind\":\"note\",\"key\":\"%s\",\"number\":%s}\n",
        detail::jsonEscape(key).c_str(), detail::number(value).c_str());
      std::fflush(m_file);
    }

    // A suite that could not run says why, so a SKIP is never mistaken for a
    // passing benchmark with no numbers.
    void skip(const std::string& suite, const std::string& reason) {
      note("skip." + suite, reason);
    }

    const AdapterInfo& info() const { return m_info; }

  private:
    void writeRunLine() {
      if (!m_file)
        return;
      std::fprintf(m_file,
        "{\"schema\":\"dxup-bench/1\",\"kind\":\"run\",\"impl\":\"%s\",\"adapter\":\"%s\",\"vendor\":\"%s\","
        "\"vendorId\":%u,\"deviceId\":%u,\"driver\":\"%s\",\"memoryBytes\":%llu,\"commit\":\"%s\","
        "\"build\":\"%s\",\"cpu\":\"%s\",\"os\":\"%s\",\"started\":\"%s\",\"pid\":%lu}\n",
        detail::jsonEscape(m_info.implementation).c_str(),
        detail::jsonEscape(m_info.adapter).c_str(),
        detail::jsonEscape(m_info.vendor).c_str(),
        m_info.vendorId, m_info.deviceId,
        detail::jsonEscape(m_info.driver).c_str(),
        static_cast<unsigned long long>(m_info.memoryBytes),
        detail::jsonEscape(m_info.commit).c_str(),
        detail::jsonEscape(m_info.buildType).c_str(),
        detail::jsonEscape(m_info.cpu).c_str(),
        detail::jsonEscape(m_info.os).c_str(),
        detail::jsonEscape(m_info.started).c_str(),
        static_cast<unsigned long>(GetCurrentProcessId()));
      std::fflush(m_file);
    }

    std::FILE* m_file = nullptr;
    AdapterInfo m_info;
  };

} // namespace bench
