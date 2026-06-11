#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

struct DownsampleResult {
    std::vector<double> timestamps;
    std::vector<double> values;
    std::vector<uint32_t> rowIndices;
};

// Min-max bucket downsample for chart transfer (target ~ pixel width buckets).
DownsampleResult DownsampleMinMax(const double* timestamps, const double* values, size_t count,
                                  size_t targetPoints);
