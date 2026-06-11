#include "Downsample.h"

#include <algorithm>
#include <cmath>

DownsampleResult DownsampleMinMax(const double* timestamps, const double* values, size_t count,
                                  size_t targetPoints) {
    DownsampleResult result;
    if (count == 0 || targetPoints == 0) {
        return result;
    }
    if (count <= targetPoints) {
        result.timestamps.assign(timestamps, timestamps + count);
        result.values.assign(values, values + count);
        result.rowIndices.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            result.rowIndices.push_back(static_cast<uint32_t>(i));
        }
        return result;
    }

    const size_t bucketCount = targetPoints / 2;
    if (bucketCount == 0) {
        result.timestamps.push_back(timestamps[0]);
        result.values.push_back(values[0]);
        result.rowIndices.push_back(0);
        return result;
    }

    const double span = static_cast<double>(count) / static_cast<double>(bucketCount);
    result.timestamps.reserve(bucketCount * 2);
    result.values.reserve(bucketCount * 2);
    result.rowIndices.reserve(bucketCount * 2);

    for (size_t b = 0; b < bucketCount; ++b) {
        const size_t start = static_cast<size_t>(std::floor(b * span));
        const size_t end = static_cast<size_t>(std::floor((b + 1) * span));
        const size_t clampedEnd = std::min(end, count);
        if (start >= clampedEnd) {
            continue;
        }

        size_t minIdx = start;
        size_t maxIdx = start;
        for (size_t i = start + 1; i < clampedEnd; ++i) {
            if (values[i] < values[minIdx]) {
                minIdx = i;
            }
            if (values[i] > values[maxIdx]) {
                maxIdx = i;
            }
        }

        if (minIdx <= maxIdx) {
            result.timestamps.push_back(timestamps[minIdx]);
            result.values.push_back(values[minIdx]);
            result.rowIndices.push_back(static_cast<uint32_t>(minIdx));
            result.timestamps.push_back(timestamps[maxIdx]);
            result.values.push_back(values[maxIdx]);
            result.rowIndices.push_back(static_cast<uint32_t>(maxIdx));
        } else {
            result.timestamps.push_back(timestamps[maxIdx]);
            result.values.push_back(values[maxIdx]);
            result.rowIndices.push_back(static_cast<uint32_t>(maxIdx));
            result.timestamps.push_back(timestamps[minIdx]);
            result.values.push_back(values[minIdx]);
            result.rowIndices.push_back(static_cast<uint32_t>(minIdx));
        }
    }

    return result;
}
