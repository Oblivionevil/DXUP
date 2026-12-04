// DXUP's performance benchmark runner.
//
//   dxup_bench.exe [--out=FILE] [--suite=SUBSTRING] [--group=cpu|gpu|hitch|translate|vendor]
//                  [--samples=N] [--list] [--verbose]
//
// Run it once with Windows' d3d11.dll/dxgi.dll next to it and once with DXUP's
// (run_benchmarks.ps1 stages both and compares the two result files), or before
// and after a change on the same adapter.
//
// The program only measures: every number goes to the results file, and
// bench_compare.py decides whether a difference is a regression. A suite that
// cannot run says why and is skipped, so a missing feature never turns into a
// silently absent benchmark.
#include "bench_common.h"

#include <cstring>

namespace {

  bool readOption(const char* argument, const char* name, std::string& value) {
    const size_t nameLength = std::strlen(name);
    if (std::strncmp(argument, name, nameLength) != 0 || argument[nameLength] != '=')
      return false;
    value = argument + nameLength + 1;
    return true;
  }

} // namespace

int main(int argc, char** argv) {
  bench::Options options;
  bool verbose = false;
  for (int i = 1; i < argc; i++) {
    std::string value;
    if (readOption(argv[i], "--out", value)) {
      options.outputPath = value;
    } else if (readOption(argv[i], "--suite", value)) {
      options.filter = value;
    } else if (readOption(argv[i], "--group", value)) {
      options.group = value;
    } else if (readOption(argv[i], "--samples", value)) {
      const int samples = std::atoi(value.c_str());
      options.samples = samples > 0 ? static_cast<unsigned>(samples) : options.samples;
    } else if (std::strcmp(argv[i], "--list") == 0) {
      options.listOnly = true;
    } else if (std::strcmp(argv[i], "--verbose") == 0) {
      verbose = true;
    } else if (std::strcmp(argv[i], "--no-results") == 0) {
      options.outputPath.clear();
    } else {
      std::printf("unknown option: %s\n", argv[i]);
      return 2;
    }
  }
  options.verbose = verbose;

  std::vector<bench::Suite> suites;
  bench::registerCpuSuites(suites);
  bench::registerGpuSuites(suites);
  bench::registerHitchSuites(suites);
  bench::registerVendorSuites(suites);

  if (options.listOnly) {
    for (const bench::Suite& suite : suites)
      std::printf("%-10s %-40s %s\n", suite.group, suite.name, suite.what);
    return 0;
  }

  bench::Context context;
  std::string error;
  if (!context.initialize(options, error)) {
    std::printf("[FAIL] initialize - %s\n", error.c_str());
    return 1;
  }

  const bench::AdapterInfo& info = context.recorder().info();
  std::printf("DXUP benchmark: %s on %s\n", info.implementation.c_str(), info.adapter.c_str());
  std::printf("  vendor %s (0x%04X:0x%04X) driver %s, %s\n", info.vendor.c_str(), info.vendorId, info.deviceId,
    info.driver.c_str(), info.cpu.c_str());
  std::printf("  commit %s, build %s, %u samples, results %s\n", info.commit.c_str(), info.buildType.c_str(),
    options.samples, options.outputPath.c_str());

  unsigned failures = 0, skipped = 0, ran = 0;
  for (const bench::Suite& suite : suites) {
    if (!options.group.empty() && options.group != suite.group)
      continue;
    if (!options.filter.empty() && std::strstr(suite.name, options.filter.c_str()) == nullptr)
      continue;
    // Each suite starts from the state the next one expects: the previous
    // suite's bindings and viewport would otherwise be its input.
    context.resetState();
    const std::string suiteName = suite.name;
    error.clear();
    if (suite.body(context, error)) {
      ran++;
      std::printf("[PASS] %s\n", suiteName.c_str());
    } else if (!error.empty() && error.rfind("SKIP:", 0) == 0) {
      skipped++;
      context.recorder().skip(suiteName, error.substr(5));
      std::printf("[SKIP] %s - %s\n", suiteName.c_str(), error.c_str() + 5);
    } else {
      failures++;
      std::printf("[FAIL] %s - %s\n", suiteName.c_str(), error.c_str());
    }
    std::fflush(stdout);
  }

  context.shutdown();
  std::printf("Summary: %u ran, %u skipped, %u failed\n", ran, skipped, failures);
  return failures == 0 ? 0 : 1;
}
