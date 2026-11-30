/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0 (the "License").  See the NOTICE file
 * distributed with this work for additional information regarding copyright
 * ownership.  You may not use this file except in compliance with the License.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */
/*
 * Copyright (C) 2026 ScyllaDB.
 */

#pragma once

#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <seastar/core/bitops.hh>
#include <seastar/core/metrics_types.hh>

/*! \file estimated_histogram.hh
 *  \brief histograms that record events and can be exported as metrics.
 *
 *  \ref seastar::metrics::histogram is only a snapshot of a histogram's
 *  numbers. The classes in this file collect the events: call add() for each
 *  event, and register the histogram with
 *  \ref seastar::metrics::make_histogram "make_histogram()".
 */

namespace seastar::metrics {

/*!
 * \addtogroup metrics
 * @{
 */

/*!
 * \brief A pseudo-exponential histogram with a fixed number of buckets.
 *
 * An exponential histogram with coefficient 'coef' is a histogram where
 * bucket 'i' has the lower limit coef^i and the upper limit coef^(i+1).
 * A pseudo-exponential histogram is similar, but the bucket limits are an
 * approximation that is cheap to compute: add() takes a few bit operations
 * and does not allocate.
 *
 * The histogram is defined by the Min and Max value limits and by a
 * Precision. All three must be a power of 2.
 *
 * A bucket includes its upper limit and excludes its lower limit, which is
 * what Prometheus expects of a bucket, both in its "le" label and in a
 * native histogram.
 *
 * The first bucket counts the values up to and including Min: there is no
 * detail below Min (lower values are not expected, but it is fine if they
 * happen). Values higher than Max are counted in the last bucket, which
 * serves as the infinity bucket (they can happen, but should be rare).
 *
 * Besides the buckets, the histogram keeps the exact sum of the added
 * values.
 *
 * Buckets distribution (limits)
 * =============================
 * The bucket limits are defined similarly to a floating-point
 * representation: they have an exponential part and a linear part.
 *
 * The exponential part is a power of 2. Each power-of-2 range (2^n..2^(n+1)]
 * is split linearly into 'Precision' buckets. The linear split is what makes
 * add() cheap. It also means that the limits match those of a real
 * exponential histogram, such as a Prometheus native histogram, only at the
 * powers of 2, and are up to 6% higher in between.
 *
 * The total number of buckets is:
 *   log2(Max/Min) * Precision + 2
 *
 * For example, if Min is 128, Max is 1024 and Precision is 4, there are 14
 * buckets. Anything up to 128 is in bucket 0, and anything above 1024 is in
 * bucket 13.
 *
 * The range (128, 1024] is split into log2(1024/128) = 3 ranges:
 * (128, 256], (256, 512], (512, 1024]
 *
 * Each range is split into 4 (the Precision), which gives the upper limits
 * of buckets 0 to 12:
 * 128| 160 192 224 256| 320 384 448 512| 640 768 896 1024
 *
 * The upper limit of bucket i is calculated from:
 * The exponential part: exp_part = 2^floor(i/Precision) * Min
 *    in the example above, 2^floor(i/4) * 128
 * The linear part: (i % Precision) * (exp_part / Precision)
 *    in the example above, (i % 4) * (exp_part / 4)
 *
 * So the upper limit of bucket 6 is:
 *    2^floor(6/4) * 128 = 256
 *    (6 % 4) * 256/4    = 128
 *    upper limit        = 384
 * and bucket 6 counts the values in (320, 384].
 *
 * Min smaller than Precision
 * ==========================
 * Min can be smaller than Precision. Values are then scaled by a power of 2
 * while looking for their bucket, so that the bucket math stays in integers,
 * and the bucket limits are scaled back to the original units. As a result,
 * the limits of the first buckets repeat: with Min 1 and Precision 4 they are
 * 1, 1, 1, 1, 2, 2, 3, 3, 4, 5, 6, 7, 8, 10... With integer values, only the
 * first of the buckets that share a limit is ever used, so each of the values
 * 1 to 8 has a bucket of its own. to_metrics_histogram()
 * still lists them all, as a native histogram needs them, and they are
 * reported as one bucket where the limits are printed.
 *
 * \tparam Min the lowest expected value. Lower values are counted as Min.
 * \tparam Max the highest value to tell apart. Higher values are counted in
 *         the infinity bucket.
 * \tparam Precision the number of buckets in each power-of-2 range.
 */
template<uint64_t Min, uint64_t Max, size_t Precision>
requires (Min < Max && std::has_single_bit(Min) && std::has_single_bit(Max) && std::has_single_bit(Precision))
class approximate_exponential_histogram {
    static constexpr unsigned PRECISION_BITS = log2floor(Precision);
    static constexpr unsigned MIN_BITS = log2floor(Min);
    // When Min < Precision, values are scaled up so that a bucket is never narrower than 1.
    static constexpr unsigned SHIFT = (PRECISION_BITS > MIN_BITS) ? (PRECISION_BITS - MIN_BITS) : 0;
    static constexpr uint64_t SCALED_MIN = Min << SHIFT;
    static constexpr uint64_t SCALED_MAX = Max << SHIFT;
    static_assert(SCALED_MAX >> SHIFT == Max, "Max is too high for this Precision");
    static constexpr unsigned NUM_EXP_RANGES = log2floor(SCALED_MAX / SCALED_MIN);
    // One bucket for the values up to Min, the buckets between Min and Max, and the infinity bucket.
    static constexpr size_t NUM_BUCKETS = NUM_EXP_RANGES * Precision + 2;
    static constexpr unsigned BASESHIFT = log2floor(SCALED_MIN);
    static constexpr uint64_t LOWER_BITS_MASK = Precision - 1;
    // The native histogram bucket whose upper limit is Min. Native bucket 0 is the one whose upper limit is 1.
    static constexpr size_t MIN_ID = log2ceil(Min) * Precision;
    std::array<uint64_t, NUM_BUCKETS> _buckets{};
    uint64_t _total_sum = 0;
public:
    /*!
     * \brief Returns the upper limit of a bucket, which the bucket includes.
     *
     * The first bucket returns Min, the last regular bucket returns Max and
     * the infinity bucket returns UINT64_MAX.
     *
     * \param bucket_id the bucket index, lower than size()
     */
    static constexpr uint64_t get_bucket_upper_limit(size_t bucket_id) noexcept {
        if (bucket_id == NUM_BUCKETS - 1) {
            return std::numeric_limits<uint64_t>::max();
        }
        unsigned exp_range = bucket_id >> PRECISION_BITS;
        uint64_t limit = (SCALED_MIN << exp_range) + ((bucket_id & LOWER_BITS_MASK) << (exp_range + BASESHIFT - PRECISION_BITS));
        return limit >> SHIFT;
    }

    /*!
     * \brief Returns the lower limit of a bucket, which the bucket excludes.
     *
     * It is the upper limit of the previous bucket. The first bucket returns
     * 0, though it does include 0.
     *
     * \param bucket_id the bucket index, lower than size()
     */
    static constexpr uint64_t get_bucket_lower_limit(size_t bucket_id) noexcept {
        return bucket_id ? get_bucket_upper_limit(bucket_id - 1) : 0;
    }

    /*!
     * \brief Returns the index of the bucket that counts a given value.
     *
     * A value lower than or equal to Min is in bucket 0.
     * A value higher than Max is in the last bucket, size() - 1.
     */
    static constexpr size_t find_bucket_index(uint64_t val) noexcept {
        if (val > Max) {
            return NUM_BUCKETS - 1;
        }
        if (val <= Min) {
            return 0;
        }
        // A bucket includes its upper limit, so look for the value just below
        uint64_t scaled_val = (val << SHIFT) - 1;
        unsigned range = log2floor(scaled_val);
        scaled_val >>= range - PRECISION_BITS; // leave the top most N+1 bits where N is the resolution.
        return (size_t(range - BASESHIFT) << PRECISION_BITS) + (scaled_val & LOWER_BITS_MASK) + 1;
    }

    /*!
     * \brief Resets all the buckets and the sum to zero.
     */
    void clear() noexcept {
        _buckets.fill(0);
        _total_sum = 0;
    }

    /*!
     * \brief Adds a value to the histogram.
     *
     * Increments the count of the bucket that holds the value, and adds the
     * value to sum().
     */
    void add(uint64_t n) noexcept {
        _buckets[find_bucket_index(n)]++;
        _total_sum += n;
    }

    /*!
     * \brief Returns the smallest value that could have been added to this histogram.
     *
     * This is the first value above the lower limit of the first non-empty
     * bucket. Returns 0 if the histogram is empty, or if its first bucket,
     * which counts all the values up to Min, is not.
     */
    uint64_t min() const noexcept {
        for (size_t i = 1; i < NUM_BUCKETS && !_buckets[0]; i++) {
            if (_buckets[i] > 0) {
                return get_bucket_lower_limit(i) + 1;
            }
        }
        return 0;
    }

    /*!
     * \brief Returns the largest value that could have been added to this histogram.
     *
     * This is the upper limit of the last non-empty bucket. If a value
     * higher than Max was added, it is UINT64_MAX. Returns 0 if the histogram
     * is empty.
     */
    uint64_t max() const noexcept {
        for (size_t i = NUM_BUCKETS; i-- > 0;) {
            if (_buckets[i] > 0) {
                return get_bucket_upper_limit(i);
            }
        }
        return 0;
    }

    /*!
     * \brief Adds the buckets and the sum of another histogram to this one.
     *
     * \return a reference to this histogram
     */
    approximate_exponential_histogram& merge(const approximate_exponential_histogram& b) noexcept {
        for (size_t i = 0; i < NUM_BUCKETS; i++) {
            _buckets[i] += b._buckets[i];
        }
        _total_sum += b._total_sum;
        return *this;
    }

    /*!
     * \brief Returns the count of a bucket.
     *
     * \param bucket the bucket index, lower than size()
     */
    uint64_t get(size_t bucket) const noexcept {
        return _buckets[bucket];
    }

    /*!
     * \brief Returns the count of a bucket, same as get().
     *
     * \param bucket the bucket index, lower than size()
     */
    uint64_t operator[](size_t bucket) const noexcept {
        return _buckets[bucket];
    }

    /*!
     * \brief Returns the estimated value at a given quantile.
     *
     * Looks for the first bucket at which the number of values, counted
     * from the lowest bucket, reaches count() * q rounded up, and returns
     * that bucket's upper limit. For example, quantile(0.5) estimates the
     * median.
     *
     * Returns Max if the quantile falls in the infinity bucket, and 0 if
     * the histogram is empty.
     *
     * \param q the quantile, a number between 0 and 1
     * \throws std::invalid_argument if \p q is out of range
     */
    uint64_t quantile(double q) const {
        if (!(q >= 0 && q <= 1.0)) {
            throw std::invalid_argument("Invalid quantile value " + std::to_string(q) + ". Value should be between 0 and 1");
        }
        auto c = count();

        if (!c) {
            return 0; // no data
        }

        auto pcount = uint64_t(std::ceil(c * q));
        uint64_t elements = 0;
        for (size_t i = 0; i < NUM_BUCKETS - 1; i++) {
            if (_buckets[i]) {
                elements += _buckets[i];
                if (elements >= pcount) {
                    return get_bucket_upper_limit(i);
                }
            }
        }
        return Max; // overflowed value is in the requested quantile
    }

    /*!
     * \brief Returns the mean of the added values, sum() / count().
     *
     * Returns 0 if the histogram is empty.
     */
    uint64_t mean() const noexcept {
        auto c = count();
        return c ? _total_sum / c : 0;
    }

    /*!
     * \brief Returns the number of buckets, including the infinity bucket.
     */
    static constexpr size_t size() noexcept {
        return NUM_BUCKETS;
    }

    /*!
     * \brief Returns the total number of values added.
     */
    uint64_t count() const noexcept {
        uint64_t sum = 0;
        for (size_t i = 0; i < NUM_BUCKETS; i++) {
            sum += _buckets[i];
        }
        return sum;
    }

    /*!
     * \brief Returns the exact sum of all the values added.
     */
    uint64_t sum() const noexcept {
        return _total_sum;
    }

    /*!
     * \brief Returns a snapshot of the histogram in the format that metrics report.
     *
     * The buckets of the result are cumulative, and each one carries its
     * upper limit. Consecutive buckets can share an upper limit (see "Min
     * smaller than Precision" above). The infinity bucket is not listed: it
     * is covered by sample_count.
     *
     * Unless Precision is higher than 256, which is the most that a native
     * histogram supports, the result also describes the histogram as a
     * Prometheus native histogram: bucket i of the result is native bucket
     * min_id + i. As the limits are not exactly those of a native histogram
     * (see "Buckets distribution" above), this is an approximation. Values
     * lower than Min, zero included, are reported in the native bucket that
     * ends at Min, and values higher than Max in the one that starts at Max.
     */
    histogram to_metrics_histogram() const {
        histogram res;
        res.buckets.resize(NUM_BUCKETS - 1);
        if (PRECISION_BITS <= 8) {
            res.native_histogram = native_histogram_info{int32_t(PRECISION_BITS), int32_t(MIN_ID)};
        }
        uint64_t cumulative_count = 0;
        for (size_t i = 0; i < NUM_BUCKETS - 1; i++) {
            cumulative_count += _buckets[i];
            res.buckets[i] = histogram_bucket{cumulative_count, double(get_bucket_upper_limit(i))};
        }
        // The count serves as the infinite bucket
        res.sample_count = cumulative_count + _buckets[NUM_BUCKETS - 1];
        res.sample_sum = _total_sum;
        return res;
    }
};

/*!
 * \brief A histogram of durations, for timing short tasks.
 *
 * Durations are recorded in microseconds. It covers the range of 0.5ms to
 * 33s with a precision of 4:
 *
 * 512us, 640us, 768us, 896us, 1024us, 1280us, 1536us, 1792us...16s, 20s, 25s, 29s, 33s (33554432us)
 */
class time_estimated_histogram : public approximate_exponential_histogram<512, 33554432, 4> {
    using base = approximate_exponential_histogram<512, 33554432, 4>;
public:
    /*!
     * \brief Adds the buckets and the sum of another histogram to this one.
     *
     * \return a reference to this histogram
     */
    time_estimated_histogram& merge(const time_estimated_histogram& b) noexcept {
        base::merge(b);
        return *this;
    }

    /*!
     * \brief Adds a duration given in microseconds.
     */
    void add_micro(uint64_t n) noexcept {
        base::add(n);
    }

    /*!
     * \brief Adds a duration, in any std::chrono unit.
     *
     * A negative duration is counted as zero.
     */
    template<typename Rep, typename Period>
    void add(std::chrono::duration<Rep, Period> latency) noexcept {
        add_micro(latency > latency.zero() ? std::chrono::duration_cast<std::chrono::microseconds>(latency).count() : 0);
    }
};

/*!
 * \brief A simplified way to define a histogram, by its highest value only.
 *
 * The buckets start at 1 and go up to Max with a precision of 4, which is a
 * growth factor of about 1.2 between buckets.
 *
 * It can also be used as a histogram of durations, in which case the values
 * are stored in microseconds.
 *
 * \tparam Max the highest value to tell apart, a power of 2. Higher values
 *         are counted in the infinity bucket.
 */
template<uint64_t Max>
class estimated_histogram_with_max : public approximate_exponential_histogram<1, Max, 4> {
    using base = approximate_exponential_histogram<1, Max, 4>;
public:
    /*!
     * \brief Adds the buckets and the sum of another histogram to this one.
     *
     * \return a reference to this histogram
     */
    estimated_histogram_with_max& merge(const estimated_histogram_with_max& b) noexcept {
        base::merge(b);
        return *this;
    }

    using base::add;

    /*!
     * \brief Adds a duration given in nanoseconds. It is stored in microseconds.
     */
    void add_nano(uint64_t n) noexcept {
        add(n / 1000);
    }

    /*!
     * \brief Adds a duration, in any std::chrono unit. It is stored in microseconds.
     *
     * A negative duration is counted as zero.
     */
    template<typename Rep, typename Period>
    void add(std::chrono::duration<Rep, Period> latency) noexcept {
        add(uint64_t(latency > latency.zero() ? std::chrono::duration_cast<std::chrono::microseconds>(latency).count() : 0));
    }
};

/*! @} */

}
