#if __has_include(<gtest/gtest.h>) && !defined(OAE_USE_MINI_GTEST)
#include <gtest/gtest.h>
#else
#include "mini_gtest.hpp"
#endif

#include "oae/dsp_engine.hpp"
#include <cmath>
#include <random>

TEST(DspEngineTest, AmpCheckBugFixVerification) {
    // Construct samples where block 1 has average 600, block 2 has average 100
    std::vector<int16_t> samples(2000);
    for (size_t i = 0; i < 1000; ++i) {
        samples[i] = (i % 2 == 0) ? 600 : -600; // Alternating signs
    }
    for (size_t i = 1000; i < 2000; ++i) {
        samples[i] = (i % 2 == 0) ? 100 : -100;
    }

    // In the buggy Java code:
    // 1) Signed sum cancelled alternating values to ~0.
    // 2) summer was never reset, accumulating across blocks.
    // In our fixed C++ code:
    // It sums std::abs(), so block 1 avg is 600, block 2 avg is 100, max_avg is 600.
    int32_t max_amp = oae::dsp::amp_check(samples);
    EXPECT_EQ(max_amp, 600);
}

TEST(DspEngineTest, SnrCalculationKnownPeak) {
    uint32_t seglen = 48000;
    uint32_t target_bin = 1264;
    std::vector<double> power_spec(seglen / 2 + 1, 100.0); // Baseline noise power = 100.0 (20 dB)

    // Inject strong tone at target_bin: power = 1000000.0 (60 dB)
    power_spec[target_bin] = 1000000.0;

    auto res = oae::dsp::calc_snr(power_spec, seglen, target_bin);

    // Signal: 10 * log10(1000000) = 60.0 dB
    // Noise: 10 * log10(100) = 20.0 dB
    // SNR: 60.0 - 20.0 = 40.0 dB
    EXPECT_NEAR(res.signal_db, 60.0, 0.1);
    EXPECT_NEAR(res.noise_db, 20.0, 0.1);
    EXPECT_NEAR(res.snr_db, 40.0, 0.1);
}

TEST(DspEngineTest, CleanSignalPassesClinicalThreshold) {
    oae::OaeConfig cfg;
    cfg.audio.sample_rate = 48000;
    cfg.audio.process_window_length_factor = 1.0;
    cfg.audio.init_signal_trim_factor = 1.0;
    cfg.test.snr_threshold_db = 7.0;

    oae::FrequencyPair pair;
    pair.f2 = 2016;
    pair.f1 = 1640;
    pair.oae_bin = 1264;
    pair.imd_bin = 2392;

    // Generate 5 seconds (240,000 samples)
    uint32_t total_samples = 5 * 48000;
    std::vector<int16_t> recording(total_samples);

    // Inject 1264 Hz tone (simulated OAE) with low noise
    for (uint32_t i = 0; i < total_samples; ++i) {
        double phase = 2.0 * M_PI * 1264.0 * (static_cast<double>(i % 48000) / 48000.0);
        double s = 150.0 * std::sin(phase);
        recording[i] = static_cast<int16_t>(s);
    }

    auto res = oae::dsp::process_frequency_pair(recording, pair, cfg);
    EXPECT_TRUE(res.pass);
    EXPECT_GT(res.snr_db, 7.0);
    EXPECT_EQ(res.segments_used, 4u);
    EXPECT_EQ(res.segments_rejected, 0u);
}

TEST(DspEngineTest, ArtifactRejectionDiscardsCorruptedBlock) {
    oae::OaeConfig cfg;
    cfg.audio.sample_rate = 48000;
    cfg.artifact.enabled = true;
    cfg.artifact.art_threshold_db = 4.0;

    oae::FrequencyPair pair;
    pair.f2 = 2016;
    pair.f1 = 1640;
    pair.oae_bin = 1264;
    pair.imd_bin = 2392;

    uint32_t total_samples = 5 * 48000;
    std::vector<int16_t> recording(total_samples);

    // Clean OAE signal everywhere
    for (uint32_t i = 0; i < total_samples; ++i) {
        double t = static_cast<double>(i) / 48000.0;
        recording[i] = static_cast<int16_t>(200.0 * std::sin(2.0 * M_PI * 1264.0 * t));
    }

    // Inject massive broadband noise burst into segment 2 (samples 96000 to 144000)
    for (uint32_t i = 96000; i < 144000; ++i) {
        recording[i] = static_cast<int16_t>((rand() % 10000) - 5000);
    }

    auto res = oae::dsp::process_frequency_pair(recording, pair, cfg);
    // Segment 2 should have been rejected due to art >= 4 dB jump
    EXPECT_EQ(res.segments_rejected, 1u);
    EXPECT_EQ(res.segments_used, 3u);
    EXPECT_TRUE(res.pass); // Remaining 3 segments still detect OAE
}

TEST(DspEngineTest, AudioHealthAndWaveformEnvelopeAndDecimatedSpectrum) {
    std::vector<int16_t> buf(48000, 0);
    for (size_t i = 0; i < buf.size(); ++i) {
        double t = static_cast<double>(i) / 48000.0;
        buf[i] = static_cast<int16_t>(16384.0 * std::sin(2.0 * M_PI * 1500.0 * t));
    }
    buf[100] = 32767;
    buf[101] = -32768;

    auto health = oae::dsp::compute_audio_health(buf);
    EXPECT_EQ(health.clipped_samples, 2u);
    EXPECT_NEAR(health.peak_dbfs, 0.0, 0.1);
    EXPECT_LT(health.rms_dbfs, -5.0);
    EXPECT_GT(health.rms_dbfs, -12.0);

    auto env = oae::dsp::compute_waveform_envelope(buf, 500);
    EXPECT_EQ(env.min_vals.size(), 500u);
    EXPECT_EQ(env.max_vals.size(), 500u);

    std::vector<double> time_data(buf.begin(), buf.end());
    auto pwr = oae::dsp::compute_power_spectrum(time_data);
    auto dec = oae::dsp::decimate_spectrum_db(pwr, 48000, 500.0, 6000.0, 512);
    EXPECT_EQ(dec.freqs_hz.size(), 512u);
    EXPECT_EQ(dec.magnitudes_db.size(), 512u);

    // Peak in decimated spectrum should align near 1500 Hz
    size_t best_idx = 0;
    for (size_t i = 1; i < dec.magnitudes_db.size(); ++i) {
        if (dec.magnitudes_db[i] > dec.magnitudes_db[best_idx]) best_idx = i;
    }
    EXPECT_NEAR(dec.freqs_hz[best_idx], 1500.0, 25.0);
}

TEST(DspEngineTest, AllRejectedStillExportsSpectrumAndFails) {
    oae::OaeConfig cfg;
    cfg.audio.sample_rate = 48000;
    cfg.artifact.enabled = true;
    cfg.artifact.amp_threshold = 500;

    oae::FrequencyPair pair;
    pair.f2 = 2016;
    pair.f1 = 1640;
    pair.oae_bin = 1264;
    pair.imd_bin = 2392;

    uint32_t total_samples = 3 * 48000;
    std::vector<int16_t> recording(total_samples);
    for (uint32_t i = 0; i < total_samples; ++i) {
        double t = static_cast<double>(i) / 48000.0;
        recording[i] = static_cast<int16_t>(2000.0 * std::sin(2.0 * M_PI * 1640.0 * t));
    }

    std::vector<double> spec_power;
    auto res = oae::dsp::process_frequency_pair(recording, pair, cfg, &spec_power);
    EXPECT_FALSE(res.pass);
    EXPECT_EQ(res.segments_used, 0u);
    EXPECT_GT(res.segments_rejected, 0u);
    EXPECT_FALSE(spec_power.empty());
}

TEST(DspEngineTest, StartupTransientDiscardedEvenWhenInitTrimZero) {
    oae::OaeConfig cfg;
    cfg.audio.sample_rate = 48000;
    cfg.audio.init_signal_trim_factor = 0.0; // Should still unconditionally discard >= 300 ms
    cfg.artifact.enabled = true;
    cfg.artifact.amp_threshold = 11700;

    oae::FrequencyPair pair{2016, 1640, 1264, 2392, true};

    // 5s capture: first 250 ms has massive AGC/clipping startup burst; rest is clean
    std::vector<int16_t> recording(5 * 48000, 0);
    for (uint32_t i = 0; i < 12000; ++i) {
        recording[i] = (i % 2 == 0) ? 32767 : -32767;
    }
    for (uint32_t i = 12000; i < recording.size(); ++i) {
        double t = static_cast<double>(i) / 48000.0;
        recording[i] = static_cast<int16_t>(1500.0 * std::sin(2.0 * M_PI * 1640.0 * t)
                                            + 200.0 * std::sin(2.0 * M_PI * 1264.0 * t));
    }

    auto res = oae::dsp::process_frequency_pair(recording, pair, cfg);
    EXPECT_EQ(res.segments_rejected, 0u);
    EXPECT_EQ(res.segments_used, 4u);
    EXPECT_TRUE(res.pass);
}

TEST(DspEngineTest, SnrDropDoesNotRejectBlocksAndFixedBlockCountHolds) {
    oae::OaeConfig cfg;
    cfg.audio.sample_rate = 48000;
    cfg.audio.init_signal_trim_factor = 0.3;
    cfg.test.target_clean_blocks = 4;
    cfg.artifact.enabled = true;

    oae::FrequencyPair pair{2016, 1640, 1264, 2392, true};

    // 6s capture (5 candidate 1s blocks after 0.3s trim) of steady low-level broadband noise:
    // random per-block fluctuations at oae_bin must NOT drop blocks via SNR-drop gating.
    uint32_t fs = 48000;
    std::vector<int16_t> recording(6 * fs, 0);
    std::mt19937 rng(42);
    std::uniform_int_distribution<int> dist(-300, 300);
    for (size_t i = 0; i < recording.size(); ++i) {
        double t = static_cast<double>(i) / fs;
        recording[i] = static_cast<int16_t>(1000.0 * std::sin(2.0 * M_PI * 1640.0 * t) + dist(rng));
    }

    // Also make candidate block 1 (index 1: [14400+48000 .. 14400+96000)) have high-frequency burst
    // so it IS rejected by art_threshold_db, and verify block 4 fills in to keep exactly 4 clean blocks.
    size_t trim = 14400;
    for (size_t i = trim + fs; i < trim + 2 * fs; ++i) {
        recording[i] = static_cast<int16_t>(dist(rng) * 15); // +23.5 dB jump > 4 dB
    }

    auto res = oae::dsp::process_frequency_pair(recording, pair, cfg);
    EXPECT_EQ(res.segments_rejected, 1u);
    EXPECT_EQ(res.segments_used, 4u);
}

TEST(DspEngineTest, LowFreqTremorAcceptedAndXrunPhaseJumpRejected) {
    oae::OaeConfig cfg;
    cfg.audio.sample_rate = 48000;
    cfg.audio.init_signal_trim_factor = 0.3;
    cfg.test.target_clean_blocks = 4;
    cfg.artifact.enabled = true;
    cfg.artifact.art_threshold_db = 4.0;

    oae::FrequencyPair pair{2016, 1640, 1264, 2392, true};
    uint32_t fs = 48000;
    size_t trim = 14400;

    // 7s capture -> 6 candidate 1s blocks after 0.3s trim, with steady low-level ear-canal noise floor
    std::vector<int16_t> recording(7 * fs, 0);
    std::mt19937 rng(99);
    std::uniform_int_distribution<int> noise_dist(-80, 80);
    for (size_t i = 0; i < recording.size(); ++i) {
        double t = static_cast<double>(i) / fs;
        recording[i] = static_cast<int16_t>(2000.0 * std::sin(2.0 * M_PI * 1640.0 * t)
                                            + 200.0 * std::sin(2.0 * M_PI * 1264.0 * t)
                                            + noise_dist(rng));
    }

    // Block 1: inject 80 Hz hand tremor (< 600 Hz) -> should NOT be dropped by >600 Hz artifact filter
    for (size_t i = trim + fs; i < trim + 2 * fs; ++i) {
        double t = static_cast<double>(i) / fs;
        double tremor = 3000.0 * std::sin(2.0 * M_PI * 80.0 * t);
        recording[i] = static_cast<int16_t>(recording[i] + tremor);
    }

    // Block 2: simulate ALSA XRUN sample slip (shift f1 + oae phase by 10 samples -> huge phase jump)
    for (size_t i = trim + 2 * fs; i < trim + 3 * fs; ++i) {
        double t = static_cast<double>(i + 10) / fs;
        recording[i] = static_cast<int16_t>(2000.0 * std::sin(2.0 * M_PI * 1640.0 * t)
                                            + 200.0 * std::sin(2.0 * M_PI * 1264.0 * t)
                                            + noise_dist(rng));
    }

    auto res = oae::dsp::process_frequency_pair(recording, pair, cfg);
    // Block 1 (tremor) accepted; Block 2 (XRUN phase jump) rejected; Blocks 0, 1, 3, 4 yield 4 clean blocks.
    EXPECT_EQ(res.segments_rejected, 1u);
    EXPECT_EQ(res.segments_used, 4u);
    EXPECT_TRUE(res.pass);
}

TEST(DspEngineTest, UnroundedSnrAndSplFloorEnforced) {
    oae::OaeConfig cfg;
    cfg.audio.sample_rate = 48000;
    cfg.audio.init_signal_trim_factor = 1.0;
    cfg.test.snr_threshold_db = 7.0;
    cfg.test.spl_threshold_db = -10.0;
    cfg.artifact.enabled = false;

    oae::FrequencyPair pair{2016, 1640, 1264, 2392, true};
    uint32_t fs = 48000;
    std::vector<int16_t> recording(5 * fs, 0);

    // Build known sideband noise (bins 1250..1280 excluding 4-bin Hann guard [1261..1267]) repeated per block
    // plus an OAE tone at 1264 Hz tuned to 6.5 dB SNR (below 7.0 dB):
    // old std::ceil(6.5) = 7.0 used to pass falsely; unrounded 6.5 < 7.0 must fail.
    std::vector<double> one_block_noise(fs, 0.0);
    for (uint32_t k = 1250; k <= 1280; ++k) {
        if (std::abs(static_cast<int>(k) - 1264) < 4) continue;
        double ph = static_cast<double>(k) * 0.7;
        for (size_t i = 0; i < fs; ++i) {
            double t = static_cast<double>(i) / fs;
            one_block_noise[i] += 200.0 * std::sin(2.0 * M_PI * static_cast<double>(k) * t + ph);
        }
    }
    for (size_t i = fs; i < recording.size(); ++i) {
        recording[i] = static_cast<int16_t>(std::round(one_block_noise[i % fs]));
    }
    auto probe = oae::dsp::process_frequency_pair(recording, pair, cfg);
    double target_sig_db = probe.noise_db + 6.5;
    double target_mag = std::sqrt(std::pow(10.0, target_sig_db / 10.0));
    double target_amp = 2.0 * target_mag / static_cast<double>(fs);

    for (size_t i = fs; i < recording.size(); ++i) {
        double t = static_cast<double>(i % fs) / fs;
        double s = one_block_noise[i % fs] + target_amp * std::sin(2.0 * M_PI * 1264.0 * t);
        recording[i] = static_cast<int16_t>(std::round(s));
    }

    auto res_65 = oae::dsp::process_frequency_pair(recording, pair, cfg);
    EXPECT_LT(res_65.snr_db, 7.0);
    EXPECT_GT(res_65.snr_db, 6.0);
    EXPECT_FALSE(res_65.pass);

    // Now test -10 dB SPL floor when mic_spl_offset_db is calibrated:
    // Inject strong +20 dB SNR OAE with amplitude 100 PCM (~ -50.3 dBFS).
    // With mic_spl_offset_db = 35.0 -> oae_spl_db ~ -15.3 dB SPL (< -10.0) => MUST FAIL
    // With mic_spl_offset_db = 45.0 -> oae_spl_db ~ -5.3 dB SPL (>= -10.0) => MUST PASS
    std::vector<int16_t> quiet_oae(5 * fs, 0);
    for (size_t i = fs; i < quiet_oae.size(); ++i) {
        double t = static_cast<double>(i - fs) / fs;
        quiet_oae[i] = static_cast<int16_t>(100.0 * std::sin(2.0 * M_PI * 1264.0 * t));
    }

    cfg.active_profile_name = "cal_test";
    oae::DeviceProfile& prof = cfg.profiles["cal_test"];
    prof.name = "cal_test";
    prof.mic_spl_offset_db = 35.0;
    auto res_low_spl = oae::dsp::process_frequency_pair(quiet_oae, pair, cfg);
    EXPECT_TRUE(res_low_spl.has_spl_calibration);
    EXPECT_GT(res_low_spl.snr_db, 7.0);
    EXPECT_LT(res_low_spl.oae_spl_db, -10.0);
    EXPECT_FALSE(res_low_spl.pass);

    prof.mic_spl_offset_db = 45.0;
    auto res_good_spl = oae::dsp::process_frequency_pair(quiet_oae, pair, cfg);
    EXPECT_TRUE(res_good_spl.has_spl_calibration);
    EXPECT_GE(res_good_spl.oae_spl_db, -10.0);
    EXPECT_TRUE(res_good_spl.pass);
}

TEST(DspEngineTest, HannWindowSuppressesSidelobesAndSumsThreeBinLobe) {
    uint32_t fs = 48000;
    // Inject fractional-frequency sine (1000.4 Hz, off-bin worst-case rectangular leakage)
    std::vector<double> signal(fs);
    for (size_t i = 0; i < fs; ++i) {
        double t = static_cast<double>(i) / static_cast<double>(fs);
        signal[i] = 4000.0 * std::sin(2.0 * M_PI * 1000.4 * t + 0.37);
    }

    auto rect_pwr = oae::dsp::compute_power_spectrum(signal);
    auto hann_pwr = oae::dsp::compute_hann_power_spectrum(signal);
    ASSERT_EQ(rect_pwr.size(), hann_pwr.size());

    auto rect_snr = oae::dsp::calc_snr(rect_pwr, fs, 1000);
    auto hann_snr = oae::dsp::calc_snr(hann_pwr, fs, 1000);

    // Hann suppresses adjacent sideband leakage > 20 dB more than rectangular FFT
    EXPECT_LT(hann_snr.noise_db, rect_snr.noise_db - 20.0);
    EXPECT_GT(hann_snr.snr_db, 50.0);

    // Check sideband bin at +6 bins (1006 Hz) is > 45 dB below 3-bin main-lobe peak
    double lobe_pwr = hann_pwr[999] + hann_pwr[1000] + hann_pwr[1001];
    double sidelobe_db = 10.0 * std::log10(std::max(hann_pwr[1006], 1e-12) / std::max(lobe_pwr, 1e-12));
    EXPECT_LT(sidelobe_db, -45.0);
}

#ifndef GTEST_INCLUDE_GTEST_GTEST_H_
int main() {
    return RUN_ALL_TESTS();
}
#endif
