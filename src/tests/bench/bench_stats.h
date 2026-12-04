// Statistics of a benchmark's samples: what a run reports and what the
// comparison tool gates on. Samples are frame times or per-operation times, in
// the metric's own unit, unordered.
//
// The reporting rules the whole suite follows:
//   * the median is the headline number: a single hijacked core, the GPU
//     boosting or Windows' scheduler move the mean, not the median;
//   * the 1% low is the mean of the slowest 1% of samples (frames slower than
//     the 99th percentile). It is the number a player feels, so no benchmark
//     may claim a win that lowers the median and raises this;
//   * hitches are the samples above median * hitchFactor: their count per
//     thousand samples is the stutter figure, which a median hides.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace bench {

  struct Summary {
    std::size_t count = 0;
    double min = 0.0;
    double max = 0.0;
    double mean = 0.0;
    double median = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double stddev = 0.0;
    // Mean of the slowest max(1, count / 100) samples: the 1% low.
    double worst1Pct = 0.0;
    // Samples above median * hitchFactor, and the same per 1000 samples.
    std::size_t hitches = 0;
    double hitchesPer1000 = 0.0;
    double hitchFactor = 2.0;
    // Standard deviation as a share of the mean, in percent: how noisy the
    // measurement itself was (a run above the noise budget is not a verdict).
    double spreadPct = 0.0;
  };

  // The sample at `fraction` of the way through an ascending vector.
  inline double percentile(const std::vector<double>& ascending, double fraction) {
    if (ascending.empty())
      return 0.0;
    if (ascending.size() == 1)
      return ascending.front();
    const double position = fraction * double(ascending.size() - 1);
    const std::size_t low = std::size_t(std::floor(position));
    const std::size_t high = (std::min)(low + 1, ascending.size() - 1);
    const double weight = position - double(low);
    return ascending[low] * (1.0 - weight) + ascending[high] * weight;
  }

  // `samples` is taken by value and sorted: the caller keeps its cursor into
  // the sweep that produced them.
  inline Summary summarize(std::vector<double> samples, double hitchFactor = 2.0) {
    Summary summary;
    summary.count = samples.size();
    // A factor of 1 or less would count half the samples as hitches: 2 then,
    // and the summary says which factor the count used.
    if (!(hitchFactor > 1.0))
      hitchFactor = 2.0;
    summary.hitchFactor = hitchFactor;
    if (samples.empty())
      return summary;

    std::sort(samples.begin(), samples.end());
    summary.min = samples.front();
    summary.max = samples.back();
    summary.median = percentile(samples, 0.5);
    summary.p95 = percentile(samples, 0.95);
    summary.p99 = percentile(samples, 0.99);

    double total = 0.0;
    for (double sample : samples)
      total += sample;
    summary.mean = total / double(samples.size());

    double squares = 0.0;
    for (double sample : samples)
      squares += (sample - summary.mean) * (sample - summary.mean);
    summary.stddev = samples.size() > 1 ? std::sqrt(squares / double(samples.size() - 1)) : 0.0;
    summary.spreadPct = summary.mean > 0.0 ? summary.stddev * 100.0 / summary.mean : 0.0;

    const std::size_t slowest = (std::max)(std::size_t(1), samples.size() / 100);
    double slowTotal = 0.0;
    for (std::size_t i = samples.size() - slowest; i < samples.size(); i++)
      slowTotal += samples[i];
    summary.worst1Pct = slowTotal / double(slowest);

    const double limit = summary.median * hitchFactor;
    for (double sample : samples) {
      if (sample > limit)
        summary.hitches++;
    }
    summary.hitchesPer1000 = 1000.0 * double(summary.hitches) / double(samples.size());
    return summary;
  }

} // namespace bench
