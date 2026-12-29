#include "cli_snr.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace roadscript::cli {
    namespace {
        // The largest squared value, 255 * 255, times this many pixels still fits in 32 bits.
        constexpr int kRunPixels = 32768;

        // Sums of squares per color channel. They are integers, so they are exact and do not depend on the order in
        // which the pixels are visited.
        struct Power {
            std::array<std::uint64_t, 3> signal{};
            std::array<std::uint64_t, 3> noise{};
        };

        template <int OriginalChannels, int MarkedChannels>
        void accumulateRow(const std::uint8_t *original, const std::uint8_t *marked, int width, Power &power) {
            constexpr int originalStep = OriginalChannels == 1 ? 0 : 1;
            constexpr int markedStep = MarkedChannels == 1 ? 0 : 1;
            for (int start = 0; start < width;) {
                const int end = start + std::min(kRunPixels, width - start);
                std::uint32_t signal0 = 0, signal1 = 0, signal2 = 0, noise0 = 0, noise1 = 0, noise2 = 0;
                for (int x = start; x < end; ++x) {
                    const std::uint8_t *in = original + static_cast<std::ptrdiff_t>(x) * OriginalChannels;
                    const std::uint8_t *out = marked + static_cast<std::ptrdiff_t>(x) * MarkedChannels;
                    const int in0 = in[0], in1 = in[originalStep], in2 = in[2 * originalStep];
                    const int diff0 = in0 - out[0], diff1 = in1 - out[markedStep], diff2 = in2 - out[2 * markedStep];
                    signal0 += static_cast<std::uint32_t>(in0 * in0);
                    signal1 += static_cast<std::uint32_t>(in1 * in1);
                    signal2 += static_cast<std::uint32_t>(in2 * in2);
                    noise0 += static_cast<std::uint32_t>(diff0 * diff0);
                    noise1 += static_cast<std::uint32_t>(diff1 * diff1);
                    noise2 += static_cast<std::uint32_t>(diff2 * diff2);
                }
                power.signal[0] += signal0;
                power.signal[1] += signal1;
                power.signal[2] += signal2;
                power.noise[0] += noise0;
                power.noise[1] += noise1;
                power.noise[2] += noise2;
                start = end;
            }
        }

        template <int OriginalChannels, int MarkedChannels>
        Power accumulate(const cv::Mat &original, const cv::Mat &marked) {
            Power power;
            for (int y = 0; y < original.rows; ++y) {
                accumulateRow<OriginalChannels, MarkedChannels>(
                    original.ptr<std::uint8_t>(y), marked.ptr<std::uint8_t>(y), original.cols, power);
            }
            return power;
        }

        template <int OriginalChannels>
        Power accumulate(const cv::Mat &original, const cv::Mat &marked) {
            switch (marked.channels()) {
                case 1: return accumulate<OriginalChannels, 1>(original, marked);
                case 3: return accumulate<OriginalChannels, 3>(original, marked);
                default: return accumulate<OriginalChannels, 4>(original, marked);
            }
        }

        Power accumulate(const cv::Mat &original, const cv::Mat &marked) {
            switch (original.channels()) {
                case 1: return accumulate<1>(original, marked);
                case 3: return accumulate<3>(original, marked);
                default: return accumulate<4>(original, marked);
            }
        }

        bool supported(const cv::Mat &image) {
            const int channels = image.channels();
            return !image.empty() && image.dims == 2 && image.depth() == CV_8U &&
                   (channels == 1 || channels == 3 || channels == 4);
        }
    } // namespace

    double signalToNoiseDb(const cv::Mat &original, const cv::Mat &marked) {
        if (!supported(original) || !supported(marked) || original.size() != marked.size()) {
            throw std::runtime_error("signalToNoiseDb expects two 8-bit images of the same size");
        }

        const Power power = accumulate(original, marked);

        // The same arithmetic, in the same order, as the Engine applies to its per-channel means.
        const double scale = 1.0 / (static_cast<double>(original.rows) * static_cast<double>(original.cols));
        const auto mean = [scale](std::uint64_t sum) { return static_cast<double>(sum) * scale; };
        const double signalPower =
            (mean(power.signal[0]) + mean(power.signal[1]) + mean(power.signal[2])) / 3.0;
        const double noisePower = (mean(power.noise[0]) + mean(power.noise[1]) + mean(power.noise[2])) / 3.0;

        if (noisePower == 0.0) return std::numeric_limits<double>::infinity();
        return 10.0 * std::log10(signalPower / noisePower);
    }
}
