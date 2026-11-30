#include "bench_common.h"

namespace bench {

  // Filled in by the GPU-bound suite (bench_gpu_suite.cpp). Kept as an empty
  // registration so the target builds while that suite is being written.
  void registerGpuSuites(std::vector<Suite>& suites) {
    (void)suites;
  }

} // namespace bench
