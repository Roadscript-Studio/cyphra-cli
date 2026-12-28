// Generates the image fixtures in tests/fixtures/input/. Every pixel is computed from a fixed seed: multi-octave value
// noise, gradients, hard-edged shapes, fine texture and sensor-like noise. No photograph, texture or other input file is
// read, and no metadata is written beyond what the JPEG format itself needs.
//
//   synth_fixtures <output-directory>
//
// The files are committed, so tests and examples do not run this. tests/fixtures/PROVENANCE.md records the build
// environment in which the output is byte-identical to the committed files.
#include <opencv2/core/utils/logger.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

// Note: "matrix minus number" and "matrix plus number" below act on the first channel only (OpenCV's scalar rule). The
// committed fixtures were produced that way, so it stays.
static cv::Mat valueNoise(int w, int h, int cell, cv::RNG &rng) {   // smooth noise: random lattice, bicubic upscale
    cv::Mat lat(h / cell + 3, w / cell + 3, CV_32FC3);
    rng.fill(lat, cv::RNG::UNIFORM, cv::Scalar::all(0), cv::Scalar::all(1));
    cv::Mat up;
    cv::resize(lat, up, cv::Size((w / cell + 3) * cell, (h / cell + 3) * cell), 0, 0, cv::INTER_CUBIC);
    return up(cv::Rect(cell, cell, w, h)).clone();
}

static cv::Mat scene(int w, int h) {
    cv::RNG rng(12345u + w * 7u + h);
    cv::Mat acc = cv::Mat::zeros(h, w, CV_32FC3);
    double amp = 1.0, total = 0;
    for (int cell = std::max(w, h) / 3; cell >= 6; cell /= 3) {   // multiscale texture
        acc += valueNoise(w, h, cell, rng) * amp;
        total += amp;
        amp *= 0.55;
    }
    acc /= total;
    cv::Mat grad(h, w, CV_32FC3);                                  // vertical colour gradient
    for (int y = 0; y < h; y++) {
        float t = float(y) / h;
        grad.row(y).setTo(cv::Scalar(0.75f - 0.35f * t, 0.65f - 0.2f * t, 0.45f + 0.25f * (1 - t)));
    }
    cv::Mat img = 0.6 * grad + 0.55 * (acc - 0.5) + 0.25;
    for (int i = 0; i < 24; i++) {                                 // hard edges
        cv::Scalar c(rng.uniform(0.1, 0.9), rng.uniform(0.1, 0.9), rng.uniform(0.1, 0.9));
        cv::Point p(rng.uniform(0, w), rng.uniform(0, h));
        if (i % 2)
            cv::circle(img, p, rng.uniform(std::max(8, w / 80), std::max(12, w / 8)), c, cv::FILLED, cv::LINE_AA);
        else
            cv::rectangle(img, p, p + cv::Point(rng.uniform(w / 60, w / 6), rng.uniform(h / 60, h / 6)), c, cv::FILLED,
                          cv::LINE_AA);
    }
    cv::Mat tex = valueNoise(w, h, 3, rng);                        // fine, high-frequency detail
    img += 0.06 * (tex - 0.5);
    cv::Mat out8;
    img.convertTo(out8, CV_8UC3, 255.0);
    cv::Mat noise(h, w, CV_8SC3);                                  // seeded sensor-like noise
    rng.fill(noise, cv::RNG::NORMAL, cv::Scalar::all(0), cv::Scalar::all(1.8));
    cv::Mat a16, n16;
    out8.convertTo(a16, CV_16SC3);
    noise.convertTo(n16, CV_16SC3);
    a16 += n16;
    a16.convertTo(out8, CV_8UC3);
    return out8;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: synth_fixtures <output-directory>\n");
        return 2;
    }
    cv::utils::logging::setLogLevel(cv::utils::logging::LOG_LEVEL_SILENT);
    const std::string dir = argv[1];
    auto save = [&](const char *name, const cv::Mat &image, const std::vector<int> &params) {
        if (!cv::imwrite(dir + "/" + name, image, params)) {
            std::fprintf(stderr, "could not write %s/%s\n", dir.c_str(), name);
            return false;
        }
        std::printf("wrote %s (%dx%d)\n", name, image.cols, image.rows);
        return true;
    };

    // General-purpose landscape scene: baseline JPEG, 4:2:0, quality 90.
    bool ok = save("sample.jpg", scene(1600, 1200), {cv::IMWRITE_JPEG_QUALITY, 90});

    // Portrait with odd width and height: progressive JPEG, 4:2:2, quality 92.
    ok &= save("sample_portrait.jpg", scene(1203, 1805),
               {cv::IMWRITE_JPEG_QUALITY, 92, cv::IMWRITE_JPEG_PROGRESSIVE, 1, cv::IMWRITE_JPEG_SAMPLING_FACTOR,
                cv::IMWRITE_JPEG_SAMPLING_FACTOR_422});

    // Exposure extremes, both with odd dimensions: highlights clipped at white, and very low luminance.
    cv::Mat bright, dark;
    scene(801, 601).convertTo(bright, CV_8UC3, 0.5, 150);
    ok &= save("sample_bright.jpg", bright, {cv::IMWRITE_JPEG_QUALITY, 90});
    scene(803, 603).convertTo(dark, CV_8UC3, 0.2, 0);
    ok &= save("sample_dark.jpg", dark, {cv::IMWRITE_JPEG_QUALITY, 90});
    return ok ? 0 : 1;
}
