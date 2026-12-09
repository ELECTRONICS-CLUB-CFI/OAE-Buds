#if __has_include(<gtest/gtest.h>) && !defined(OAE_USE_MINI_GTEST)
#include <gtest/gtest.h>
#else
#include "mini_gtest.hpp"
#endif

#include "oae/calibrator.hpp"
#include "oae/signal_gen.hpp"
#include "oae/dsp_engine.hpp"
#include <cmath>
#include <algorithm>

TEST(CalibratorTest, FitCheckerSealProgression) {
    oae::FitCheckConfig cfg;
    cfg.seal_check_threshold = 200;
    cfg.seal_occlusion_threshold = 500;
    cfg.consecutive_pass_buffers = 25;

    oae::calib::FitChecker checker(cfg, 48000);
    EXPECT_FALSE(checker.is_sealed());

    // Generate a buffer with RMS envelope around 350 (inside [200, 500])
    std::vector<int16_t> good_buffer(1000, 350);

    // Feed 24 good buffers -> still not sealed
    for (int i = 0; i < 24; ++i) {
        bool sealed = checker.process_buffer(good_buffer);
        EXPECT_FALSE(sealed);
    }
    EXPECT_EQ(checker.consecutive_good_buffers(), 24u);

    // 25th good buffer -> sealed!
    bool sealed = checker.process_buffer(good_buffer);
    EXPECT_TRUE(sealed);
    EXPECT_TRUE(checker.is_sealed());

    // An occluded buffer (> 500) resets sealing
    std::vector<int16_t> bad_buffer(1000, 800);
    checker.process_buffer(bad_buffer);
    EXPECT_FALSE(checker.is_sealed());
    EXPECT_EQ(checker.consecutive_good_buffers(), 0u);
}

TEST(CalibratorTest, ChirpLatencyRecovery) {
    uint32_t fs = 48000;
    double duration = 0.1;
    auto chirp = oae::signal_gen::make_linear_chirp(1000.0, 4000.0, duration, fs, 0.0, 0.5);

    // Construct a received buffer delayed by exactly 1200 samples
    size_t delay = 1200;
    std::vector<double> preamble(chirp.begin(), chirp.end());
    std::vector<double> rx(24000, 0.0); // 0.5s window
    for (size_t i = 0; i < chirp.size() && (i + delay) < rx.size(); ++i) {
        rx[i + delay] = chirp[i];
    }

    auto xcorr = oae::dsp::xcorr_fft(preamble, rx);
    // Find peak index
    size_t max_idx = 0;
    double max_val = 0.0;
    for (size_t i = 0; i < xcorr.size(); ++i) {
        if (xcorr[i] > max_val) {
            max_val = xcorr[i];
            max_idx = i;
        }
    }

    EXPECT_NEAR(static_cast<double>(max_idx), static_cast<double>(delay), 2.0);
}

TEST(CalibratorTest, SplAndGainCalculationClamping) {
    oae::CalibrationPolynomials calib;
    calib.p1 = {1.0};
    calib.p2 = {-50.0};
    calib.a = {1e-7};
    calib.b = {0.115};
    calib.spl_targets = {60.0};
    calib.defaults = {0.15};
    calib.maxvals = {0.50};

    // Synthesize a segment with known amplitude
    std::vector<double> seg(4800, 0.0);
    // 1640 Hz tone with known amplitude
    for (size_t i = 0; i < seg.size(); ++i) {
        seg[i] = 2000.0 * std::sin(2.0 * M_PI * 1640.0 * i / 48000.0);
    }

    auto [gain, amp] = oae::calib::Calibrator::compute_tone_spl_and_gain(1640, seg, 0, calib);
    EXPECT_GT(amp, 0.0);
    EXPECT_LE(gain, calib.maxvals[0]); // Must be clamped if it exceeds max
    EXPECT_GT(gain, 0.0);
}

TEST(CalibratorTest, ExactWindowedDftEliminates10HzBinNullAt4969Hz) {
    oae::CalibrationPolynomials calib;
    calib.p1 = {1.0};
    calib.p2 = {-50.0};
    calib.a = {1e-7};
    calib.b = {0.115};
    calib.spl_targets = {60.0};
    calib.defaults = {0.15};
    calib.maxvals = {0.50};

    constexpr size_t n = 4800; // 0.1s window (old 10 Hz FFT bin grid truncated 4969 -> 4960 near null!)
    std::vector<double> seg_1640(n);
    std::vector<double> seg_4969(n);
    for (size_t i = 0; i < n; ++i) {
        seg_1640[i] = 2000.0 * std::sin(2.0 * M_PI * 1640.0 * i / 48000.0);
        seg_4969[i] = 2000.0 * std::sin(2.0 * M_PI * 4969.0 * i / 48000.0);
    }

    auto [g_on, amp_1640] = oae::calib::Calibrator::compute_tone_spl_and_gain(1640, seg_1640, 0, calib, 48000);
    auto [g_off, amp_4969] = oae::calib::Calibrator::compute_tone_spl_and_gain(4969, seg_4969, 0, calib, 48000);
    (void)g_on;
    (void)g_off;

    // Equal-amplitude tones at on-bin 1640 Hz and off-bin 4969 Hz must measure within 0.1 dB
    EXPECT_NEAR(amp_1640, amp_4969, 0.1);
    EXPECT_NEAR(amp_4969, 20.0 * std::log10(2000.0 * 4800.0 / 2.0), 0.15);
}

TEST(CalibratorTest, LinearNormalizedXcorrHasNoCircularWraparound) {
    uint32_t fs = 48000;
    auto chirp = oae::signal_gen::make_linear_chirp(1000.0, 4000.0, 0.1, fs, 0.0, 0.5);
    std::vector<double> preamble(chirp.begin(), chirp.end());

    // Case A: full chirp at tail lag = 19200 inside 24000-sample buffer -> normalized peak ~1.0
    std::vector<double> rx(24000, 0.0);
    size_t delay = 19200;
    for (size_t i = 0; i < preamble.size() && (delay + i) < rx.size(); ++i) {
        rx[delay + i] = preamble[i];
    }

    auto corr = oae::dsp::xcorr_fft(preamble, rx);
    ASSERT_EQ(corr.size(), rx.size());
    EXPECT_LT(std::abs(corr[0]), 0.05);

    size_t max_idx = 0;
    double max_val = -1.0;
    for (size_t i = 0; i < corr.size(); ++i) {
        EXPECT_LE(corr[i], 1.0001);
        if (corr[i] > max_val) {
            max_val = corr[i];
            max_idx = i;
        }
    }
    EXPECT_EQ(max_idx, delay);
    EXPECT_GT(max_val, 0.99);

    // Case B: circular FFT without zero-padding would wrap negative-lag energy from rx[0..2400)
    // onto lag 21600; linear xcorr must keep lag 21600 near zero.
    std::vector<double> rx_wrap(24000, 0.0);
    for (size_t i = 0; i < 2400; ++i) {
        rx_wrap[i] = preamble[2400 + i];
    }
    auto corr_wrap = oae::dsp::xcorr_fft(preamble, rx_wrap);
    ASSERT_EQ(corr_wrap.size(), rx_wrap.size());
    EXPECT_LT(std::abs(corr_wrap[21600]), 0.05);
}

TEST(CalibratorTest, FullCalibrationSyncValidatesLatencyAndConfidence) {
    auto cfg_opt = oae::OaeConfig::load_from_file("../config/oae_config.toml", "ugreen_80864_rpi5");
    if (!cfg_opt.has_value()) {
        cfg_opt = oae::OaeConfig::load_from_file("config/oae_config.toml", "ugreen_80864_rpi5");
    }
    ASSERT_TRUE(cfg_opt.has_value());
    oae::OaeConfig cfg = *cfg_opt;

    auto tx_stereo = oae::signal_gen::make_calib_sequence(cfg, cfg.active_profile());
    size_t tx_frames = tx_stereo.size() / 2;
    size_t extra = static_cast<size_t>(cfg.audio.sample_rate * cfg.vol_calib.pad_duration_seconds);

    // 1. Valid loopback with 20 ms hardware delay -> calib_seq starts with 100 ms pad -> ~120 ms onset
    size_t hw_delay = 960; // 20 ms
    std::vector<int16_t> rx_good(tx_frames + extra + hw_delay, 0);
    for (size_t i = 0; i < tx_frames; ++i) {
        int32_t mono = (static_cast<int32_t>(tx_stereo[2 * i]) + static_cast<int32_t>(tx_stereo[2 * i + 1])) / 4;
        rx_good[i + hw_delay] = static_cast<int16_t>(mono);
    }

    oae::DeviceProfile prof_good = cfg.active_profile();
    auto res_good = oae::calib::Calibrator::calibrate(rx_good, cfg, prof_good);
    EXPECT_TRUE(res_good.success);
    EXPECT_NEAR(res_good.chirp_latency_ms, 120.0, 2.0);
    EXPECT_GT(res_good.chirp_peak_to_rms, 5.0);
    EXPECT_EQ(res_good.calibrated_vol3.size(), 8u);

    // 2. Out-of-window latency (< 5 ms) must fail and preserve original vol3
    auto chirp_only = oae::signal_gen::make_linear_chirp(
        cfg.vol_calib.chirp_start_hz, cfg.vol_calib.chirp_end_hz,
        cfg.vol_calib.chirp_duration_seconds, cfg.audio.sample_rate, 0.0, 0.5);
    std::vector<int16_t> rx_early(tx_frames + extra, 0);
    for (size_t i = 0; i < chirp_only.size(); ++i) {
        rx_early[i + 48] = chirp_only[i]; // 1 ms onset (< 5 ms)
    }
    oae::DeviceProfile prof_early = cfg.active_profile();
    auto original_vol3 = prof_early.vol3;
    auto res_early = oae::calib::Calibrator::calibrate(rx_early, cfg, prof_early);
    EXPECT_FALSE(res_early.success);
    EXPECT_LT(res_early.chirp_latency_ms, 5.0);
    EXPECT_EQ(prof_early.vol3, original_vol3);

    // 3. Out-of-window latency (> 300 ms) must fail
    std::vector<int16_t> rx_late(tx_frames + extra + 16800, 0);
    for (size_t i = 0; i < chirp_only.size(); ++i) {
        rx_late[i + 16800] = chirp_only[i]; // 350 ms onset (> 300 ms)
    }
    oae::DeviceProfile prof_late = cfg.active_profile();
    auto res_late = oae::calib::Calibrator::calibrate(rx_late, cfg, prof_late);
    EXPECT_FALSE(res_late.success);
    EXPECT_GT(res_late.chirp_latency_ms, 300.0);

    // 4. Broadband noise (no chirp) must fail peak-to-RMS confidence check
    std::vector<int16_t> rx_noise(tx_frames + extra, 0);
    uint32_t rng = 98765u;
    for (size_t i = 0; i < rx_noise.size(); ++i) {
        rng = rng * 1664525u + 1013904223u;
        rx_noise[i] = static_cast<int16_t>((static_cast<int32_t>(rng >> 16) % 6000) - 3000);
    }
    oae::DeviceProfile prof_noise = cfg.active_profile();
    auto res_noise = oae::calib::Calibrator::calibrate(rx_noise, cfg, prof_noise);
    EXPECT_FALSE(res_noise.success);
    EXPECT_LT(res_noise.chirp_peak_to_rms, 5.0);
}

#ifndef GTEST_INCLUDE_GTEST_GTEST_H_
int main() {
    return RUN_ALL_TESTS();
}
#endif
