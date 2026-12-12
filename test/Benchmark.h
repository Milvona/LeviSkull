#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace leviskull::benchmarks {

void stressDisplays();

using Clock = std::chrono::steady_clock;

template <typename Before, typename After>
void compare(
    std::string_view name, std::size_t iterations, Before before, After after, std::string_view unit = "view") {
    std::array<double, 5> oldTimes{}, newTimes{};
    const auto            time = [&](auto operation, double& perView) {
        std::uint64_t checksum = 0;
        const auto    start    = Clock::now();
        for (std::size_t i = 0; i < iterations; ++i) {
            checksum += operation(i);
        }
        perView =
            std::chrono::duration<double, std::nano>(Clock::now() - start).count() / static_cast<double>(iterations);
        return checksum;
    };
    for (std::size_t sample = 0; sample < oldTimes.size(); ++sample) {
        std::uint64_t oldSum, newSum;
        if (sample % 2 == 0) {
            oldSum = time(before, oldTimes[sample]);
            newSum = time(after, newTimes[sample]);
        } else {
            newSum = time(after, newTimes[sample]);
            oldSum = time(before, oldTimes[sample]);
        }
        if (oldSum != newSum || oldSum == 0) {
            throw std::runtime_error("Benchmark mismatch: " + std::string(name));
        }
    }
    std::ranges::sort(oldTimes);
    std::ranges::sort(newTimes);
    std::cout << name << ": " << std::fixed << std::setprecision(1) << oldTimes[2] << " -> " << newTimes[2] << " ns/"
              << unit << " (" << std::setprecision(2) << oldTimes[2] / newTimes[2] << "x, median of five)\n";
}

} // namespace leviskull::benchmarks
