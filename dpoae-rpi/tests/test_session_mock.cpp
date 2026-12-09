#if __has_include(<gtest/gtest.h>) && !defined(OAE_USE_MINI_GTEST)
#include <gtest/gtest.h>
#else
#include "mini_gtest.hpp"
#endif

#include "oae/session_runner.hpp"
#include "mock_audio_engine.hpp"
#include <cmath>
#include <filesystem>
#include <fstream>

TEST(SessionMockTest, ClinicalPassRuleThreeOfFour) {
    oae::OaeConfig cfg;
    cfg.fit_check.enabled = false;
    cfg.vol_calib.enabled = false; // Fast test focused on 4-pair evaluation
    cfg.test.pass_rule_min_frequencies = 3;

    oae::test::MockAudioEngine mock_audio;

    // We have 4 frequency pairs: 2016 (oae 1264), 2953 (oae 1923), 3985 (oae 2579), 4969 (oae 3187)
    // Make 3 of them pass (1264, 1923, 2579) and 1 fail (3187)
    uint32_t total_samples = 5 * 48000;
    std::vector<uint32_t> oae_freqs = {1264, 1923, 2579, 3187};

    for (int i = 0; i < 4; ++i) {
        std::vector<int16_t> resp(total_samples, 0);
        double amp = (i < 3) ? 300.0 : 0.0; // i=0,1,2 have high OAE amplitude; i=3 is silence/fail
        for (uint32_t s = 0; s < total_samples; ++s) {
            double t = static_cast<double>(s) / 48000.0;
            resp[s] = static_cast<int16_t>(amp * std::sin(2.0 * M_PI * oae_freqs[i] * t));
        }
        mock_audio.enqueue_response(std::move(resp));
    }

    oae::session::SessionRunner runner(cfg, mock_audio);
    auto summary = runner.run_session("patient_42", "left", "./test_results", false);

    EXPECT_EQ(summary.passed_count, 3u);
    EXPECT_EQ(summary.verdict, "Pass");
    EXPECT_EQ(summary.results.size(), 4u);
    EXPECT_TRUE(summary.results[0].pass);
    EXPECT_TRUE(summary.results[1].pass);
    EXPECT_TRUE(summary.results[2].pass);
    EXPECT_FALSE(summary.results[3].pass);
}

TEST(SessionMockTest, ClinicalReferRuleLessThanThreePassed) {
    oae::OaeConfig cfg;
    cfg.fit_check.enabled = false;
    cfg.vol_calib.enabled = false;
    cfg.test.pass_rule_min_frequencies = 3;

    oae::test::MockAudioEngine mock_audio;
    uint32_t total_samples = 5 * 48000;

    // All 4 pairs fail (silence/weak noise)
    for (int i = 0; i < 4; ++i) {
        std::vector<int16_t> resp(total_samples, 5);
        mock_audio.enqueue_response(std::move(resp));
    }

    oae::session::SessionRunner runner(cfg, mock_audio);
    auto summary = runner.run_session("patient_99", "right", "./test_results", false);

    EXPECT_LT(summary.passed_count, 3u);
    EXPECT_EQ(summary.verdict, "Refer");
}

TEST(SessionMockTest, JsonSummarySerialization) {
    oae::session::SessionSummary s;
    s.session_id = "sess_test_123";
    s.patient_id = "123";
    s.ear = "right";
    s.notes = "Patient was quiet";
    s.verdict = "Pass";
    s.passed_count = 3;
    s.total_active_frequencies = 4;
    s.noise_check_result = "noise-pass";

    oae::dsp::DpoaeResult r;
    r.f2 = 2016;
    r.f1 = 1640;
    r.signal_db = 45.0;
    r.noise_db = 30.0;
    r.snr_db = 15.0;
    r.pass = true;
    s.results.push_back(r);

    std::string json = s.to_json();
    EXPECT_NE(json.find("\"session_id\": \"sess_test_123\""), std::string::npos);
    EXPECT_NE(json.find("\"patient_id\": \"123\""), std::string::npos);
    EXPECT_NE(json.find("\"notes\": \"Patient was quiet\""), std::string::npos);
    EXPECT_NE(json.find("\"verdict\": \"Pass\""), std::string::npos);
    EXPECT_NE(json.find("\"snr_db\": 15.0"), std::string::npos);
}

TEST(SessionMockTest, JsonStreamSessionExecution) {
    oae::OaeConfig cfg;
    cfg.fit_check.enabled = false;
    cfg.vol_calib.enabled = false;
    cfg.test.pass_rule_min_frequencies = 3;

    oae::test::MockAudioEngine mock_audio;
    uint32_t total_samples = 5 * 48000;
    std::vector<uint32_t> oae_freqs = {1264, 1923, 2579, 3187};

    for (size_t i = 0; i < 4; ++i) {
        std::vector<int16_t> resp(total_samples);
        for (size_t s = 0; s < total_samples; ++s) {
            double t = static_cast<double>(s) / 48000.0;
            resp[s] = static_cast<int16_t>(100.0 * std::sin(2.0 * M_PI * oae_freqs[i] * t));
        }
        mock_audio.enqueue_response(std::move(resp));
    }

    oae::session::SessionRunner runner(cfg, mock_audio);
    auto summary = runner.run_session("test_stream_user", "left", "./test_results", false, true, "sess_abc", "Test note");

    EXPECT_EQ(summary.session_id, "sess_abc");
    EXPECT_EQ(summary.notes, "Test note");
    EXPECT_EQ(summary.patient_id, "test_stream_user");
    EXPECT_EQ(summary.verdict, "Pass");
}

TEST(SessionMockTest, DevTelemetryWritesSidecarFile) {
    oae::OaeConfig cfg;
    cfg.fit_check.enabled = false;
    cfg.vol_calib.enabled = false;
    cfg.test.pass_rule_min_frequencies = 3;

    oae::test::MockAudioEngine mock_audio;
    uint32_t total_samples = 5 * 48000;
    std::vector<uint32_t> oae_freqs = {1264, 1923, 2579, 3187};
    for (size_t i = 0; i < 4; ++i) {
        std::vector<int16_t> resp(total_samples);
        for (size_t s = 0; s < total_samples; ++s) {
            double t = static_cast<double>(s) / 48000.0;
            resp[s] = static_cast<int16_t>(150.0 * std::sin(2.0 * M_PI * oae_freqs[i] * t));
        }
        mock_audio.enqueue_response(std::move(resp));
    }

    oae::session::SessionRunner runner(cfg, mock_audio);
    auto summary = runner.run_session("dev_user", "left", "./test_results", false, false, "sess_dev", "", nullptr, true);

    EXPECT_FALSE(summary.dev_telemetry_file.empty());
    EXPECT_TRUE(std::filesystem::exists(summary.dev_telemetry_file));

    std::ifstream in(summary.dev_telemetry_file);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_NE(content.find("\"freqs_hz\""), std::string::npos);
    EXPECT_NE(content.find("\"magnitudes_db\""), std::string::npos);
    EXPECT_NE(content.find("\"clipped_samples\""), std::string::npos);
}

TEST(SessionMockTest, ToneTestClampsSafetyAmplitudeAndDetectsPeak) {
    oae::OaeConfig cfg;
    oae::test::MockAudioEngine mock_audio;

    // Enqueue 1.3s (62,400 samples) 1200.4 Hz loopback tone with 480-sample onset latency
    std::vector<int16_t> rx(62400, 0);
    for (size_t s = 480; s < rx.size(); ++s) {
        double t = static_cast<double>(s) / 48000.0;
        rx[s] = static_cast<int16_t>(2000.0 * std::sin(2.0 * M_PI * 1200.0 * t));
    }
    mock_audio.enqueue_response(std::move(rx));

    oae::session::SessionRunner runner(cfg, mock_audio);
    oae::session::ToneTestConfig opts;
    opts.channel = "left";
    opts.freq_hz = 1200.0;
    opts.duration_s = 1.0; // Should clamp up to >= 1.3s so skip + 48000 never zero-pads
    opts.amplitude = 0.99; // Exceeds safety ceiling!
    opts.output_dir = "./test_results";
    opts.verbose = false;

    auto res = runner.run_tone_test(opts);
    EXPECT_GE(res.duration_s, 1.3);
    EXPECT_NEAR(res.amplitude_requested, 0.99, 1e-6);
    EXPECT_NEAR(res.amplitude_applied, oae::session::ToneTestConfig::kMaxSafeAmplitude, 1e-6);
    EXPECT_NEAR(res.measured_peak_hz, 1200.0, 2.0);
    EXPECT_NEAR(res.latency_ms, 10.0, 0.5);
    EXPECT_EQ(res.clipped_samples, 0u);
    EXPECT_FALSE(res.wav_file.empty());
    EXPECT_TRUE(std::filesystem::exists(res.wav_file));
    EXPECT_FALSE(res.dev_telemetry_file.empty());
    EXPECT_TRUE(std::filesystem::exists(res.dev_telemetry_file));
    EXPECT_GT(res.snr_db, 50.0);

    // Also verify delayed onset (250 ms silence) with fractional frequency (1000.3 Hz)
    // still slices a clean 48,000-sample steady-state Hann window without zero-padding leakage.
    std::vector<int16_t> delayed_rx(72000, 0); // 1.5s capture, 250 ms (12,000 samples) latency
    for (size_t s = 12000; s < delayed_rx.size(); ++s) {
        double t = static_cast<double>(s) / 48000.0;
        delayed_rx[s] = static_cast<int16_t>(2500.0 * std::sin(2.0 * M_PI * 1000.3 * t));
    }
    mock_audio.enqueue_response(std::move(delayed_rx));
    opts.freq_hz = 1000.0;
    opts.duration_s = 1.5;
    opts.amplitude = 0.2;
    auto res_delayed = runner.run_tone_test(opts);
    EXPECT_NEAR(res_delayed.latency_ms, 250.0, 1.0);
    EXPECT_NEAR(res_delayed.measured_peak_hz, 1000.0, 1.5);
    EXPECT_GT(res_delayed.snr_db, 50.0);

    std::ifstream dev_in(res.dev_telemetry_file);
    std::string dev_json((std::istreambuf_iterator<char>(dev_in)), std::istreambuf_iterator<char>());
    EXPECT_NE(dev_json.find("\"run_type\": \"tone_test\""), std::string::npos);
    EXPECT_NE(dev_json.find("\"analysis_mode\": \"single_tone\""), std::string::npos);
    EXPECT_NE(dev_json.find("\"thd_percent\""), std::string::npos);
    EXPECT_NE(dev_json.find("\"freqs_hz\""), std::string::npos);
}

TEST(SessionMockTest, AnalyzeWavSupportsMonoAndStereoPcm) {
    std::filesystem::create_directories("./test_results");
    const std::string mono_path = "./test_results/analyze_test_mono.wav";

    // Generate 1s 1500 Hz tone + 10% 3000 Hz 2nd harmonic at 48 kHz
    std::vector<int16_t> samples(48000);
    for (size_t i = 0; i < samples.size(); ++i) {
        double t = static_cast<double>(i) / 48000.0;
        double val = 2000.0 * std::sin(2.0 * M_PI * 1500.0 * t)
                   + 200.0 * std::sin(2.0 * M_PI * 3000.0 * t);
        samples[i] = static_cast<int16_t>(val);
    }
    ASSERT_TRUE(oae::session::SessionRunner::save_wav(mono_path, samples, 48000));

    std::string out_json;
    std::string err;
    oae::session::WavAnalysisOptions opts;
    opts.label = "Bench Mono";
    ASSERT_TRUE(oae::session::SessionRunner::analyze_wav_file(mono_path, opts, out_json, &err));
    EXPECT_TRUE(err.empty());
    EXPECT_NE(out_json.find("\"run_type\": \"wav_analysis\""), std::string::npos);
    EXPECT_NE(out_json.find("\"measured_peak_hz\": 1500.0"), std::string::npos);
    EXPECT_NE(out_json.find("\"h2_bin\": 3000"), std::string::npos);
    EXPECT_NE(out_json.find("\"thd_percent\": 10.00"), std::string::npos);

    // Also test stereo 44.1 kHz WAV loading & downmixing
    const std::string stereo_path = "./test_results/analyze_test_stereo.wav";
    uint32_t fs_stereo = 44100;
    uint32_t frames = fs_stereo;
    uint32_t subchunk2 = frames * 4;
    uint32_t chunk_sz = 36 + subchunk2;
    std::ofstream out(stereo_path, std::ios::binary);
    uint16_t pcm_fmt = 1, chans = 2, align = 4, bps = 16;
    uint32_t subchunk1 = 16, byte_rate = fs_stereo * 4;
    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&chunk_sz), 4);
    out.write("WAVEfmt ", 8);
    out.write(reinterpret_cast<const char*>(&subchunk1), 4);
    out.write(reinterpret_cast<const char*>(&pcm_fmt), 2);
    out.write(reinterpret_cast<const char*>(&chans), 2);
    out.write(reinterpret_cast<const char*>(&fs_stereo), 4);
    out.write(reinterpret_cast<const char*>(&byte_rate), 4);
    out.write(reinterpret_cast<const char*>(&align), 2);
    out.write(reinterpret_cast<const char*>(&bps), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&subchunk2), 4);
    for (uint32_t i = 0; i < frames; ++i) {
        double t = static_cast<double>(i) / static_cast<double>(fs_stereo);
        int16_t v = static_cast<int16_t>(3000.0 * std::sin(2.0 * M_PI * 2000.0 * t));
        out.write(reinterpret_cast<const char*>(&v), 2);
        out.write(reinterpret_cast<const char*>(&v), 2);
    }
    out.close();

    std::string stereo_json;
    ASSERT_TRUE(oae::session::SessionRunner::analyze_wav_file(stereo_path, opts, stereo_json, &err));
    EXPECT_NE(stereo_json.find("\"sample_rate\": 44100"), std::string::npos);
    EXPECT_NE(stereo_json.find("\"measured_peak_hz\": 2000.0"), std::string::npos);

    // Dual-tone DPOAE WAV (f1=1640 Hz softer than f2=2016 Hz, plus 2f1-f2=1264 Hz) auto-detects dual_tone
    const std::string dual_path = "./test_results/analyze_test_dual.wav";
    std::vector<int16_t> dual_samples(48000);
    for (size_t i = 0; i < dual_samples.size(); ++i) {
        double t = static_cast<double>(i) / 48000.0;
        double val = 1500.0 * std::sin(2.0 * M_PI * 1640.0 * t)
                   + 3000.0 * std::sin(2.0 * M_PI * 2016.0 * t)
                   + 200.0 * std::sin(2.0 * M_PI * 1264.0 * t);
        dual_samples[i] = static_cast<int16_t>(val);
    }
    ASSERT_TRUE(oae::session::SessionRunner::save_wav(dual_path, dual_samples, 48000));

    std::string dual_json;
    oae::session::WavAnalysisOptions auto_opts;
    ASSERT_TRUE(oae::session::SessionRunner::analyze_wav_file(dual_path, auto_opts, dual_json, &err));
    EXPECT_NE(dual_json.find("\"analysis_mode\": \"dual_tone\""), std::string::npos);
    EXPECT_NE(dual_json.find("\"f1\": 1640"), std::string::npos);
    EXPECT_NE(dual_json.find("\"f2\": 2016"), std::string::npos);
    EXPECT_NE(dual_json.find("\"oae_bin\": 1264"), std::string::npos);
    EXPECT_NE(dual_json.find("\"imd_bin\": 2392"), std::string::npos);

    // DSP override filtering (amp_threshold + art_threshold_db) on 5s WAV
    std::vector<int16_t> long_samples(5 * 48000, 0);
    uint32_t rng = 12345u;
    for (size_t i = 0; i < long_samples.size(); ++i) {
        double t = static_cast<double>(i) / 48000.0;
        rng = rng * 1664525u + 1013904223u;
        double tiny_noise = static_cast<double>((static_cast<int32_t>(rng >> 16) % 41) - 20);
        double val = 1500.0 * std::sin(2.0 * M_PI * 1640.0 * t)
                   + 3000.0 * std::sin(2.0 * M_PI * 2016.0 * t)
                   + 200.0 * std::sin(2.0 * M_PI * 1264.0 * t)
                   + tiny_noise;
        long_samples[i] = static_cast<int16_t>(val);
    }
    // Inject broadband burst (< 6 kHz) into block 2 (samples 96000..144000)
    for (size_t i = 96000; i < 144000; ++i) {
        rng = rng * 1664525u + 1013904223u;
        int16_t noise = static_cast<int16_t>((static_cast<int32_t>(rng >> 16) % 10000) - 5000);
        long_samples[i] = noise;
    }
    const std::string long_path = "./test_results/analyze_test_overrides.wav";
    ASSERT_TRUE(oae::session::SessionRunner::save_wav(long_path, long_samples, 48000));

    // Low amp_threshold=500 rejects all blocks (~2800 mean |PCM|)
    oae::session::WavAnalysisOptions strict_amp;
    strict_amp.apply_dsp_filters = true;
    strict_amp.amp_threshold = 500;
    strict_amp.art_threshold_db = 4.0;
    std::string strict_json;
    ASSERT_TRUE(oae::session::SessionRunner::analyze_wav_file(long_path, strict_amp, strict_json, &err));
    EXPECT_NE(strict_json.find("\"overrides_applied\": true"), std::string::npos);
    EXPECT_NE(strict_json.find("\"segments_used\": 0"), std::string::npos);
    EXPECT_NE(strict_json.find("\"segments_rejected\": 4"), std::string::npos);
    EXPECT_NE(strict_json.find("\"pass\": false"), std::string::npos);

    // Raising amp_threshold=5000 accepts clean blocks and rejects the burst block via art_threshold_db=4.0
    oae::session::WavAnalysisOptions relaxed_amp;
    relaxed_amp.apply_dsp_filters = true;
    relaxed_amp.amp_threshold = 5000;
    relaxed_amp.art_threshold_db = 4.0;
    relaxed_amp.snr_threshold_db = 7.0;
    std::string relaxed_json;
    ASSERT_TRUE(oae::session::SessionRunner::analyze_wav_file(long_path, relaxed_amp, relaxed_json, &err));
    EXPECT_NE(relaxed_json.find("\"segments_used\": 3"), std::string::npos);
    EXPECT_NE(relaxed_json.find("\"segments_rejected\": 1"), std::string::npos);
    EXPECT_NE(relaxed_json.find("\"pass\": true"), std::string::npos);

    // Raising art_threshold_db=80.0 also accepts the burst block (0 rejected)
    relaxed_amp.art_threshold_db = 80.0;
    std::string high_art_json;
    ASSERT_TRUE(oae::session::SessionRunner::analyze_wav_file(long_path, relaxed_amp, high_art_json, &err));
    EXPECT_NE(high_art_json.find("\"segments_used\": 4"), std::string::npos);
    EXPECT_NE(high_art_json.find("\"segments_rejected\": 0"), std::string::npos);
}

namespace {

double parse_json_number_field(const std::string& json, const std::string& key) {
    std::string pat = "\"" + key + "\": ";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return -9999.0;
    return std::stod(json.substr(pos + pat.size()));
}

} // namespace

TEST(SessionMockTest, DualToneCouplerCoherentAveragingAndImdMetrics) {
    constexpr uint32_t fs = 48000;
    auto make_coupler = [&](double duration_s, uint32_t seed, double imd_amp, bool inject_xrun) {
        size_t n = static_cast<size_t>(std::round(duration_s * fs));
        std::vector<int16_t> pcm(n, 0);
        uint32_t rng = seed;
        // Zero-pad first 100 ms + active steady dual tone (f1=1640 Hz @ 3000, f2=2016 Hz @ 949 = -10 dB)
        for (size_t i = 4800; i < n; ++i) {
            double t = static_cast<double>(i) / fs;
            rng = rng * 1664525u + 1013904223u;
            double noise = static_cast<double>((static_cast<int32_t>(rng >> 16) % 201) - 100);
            // If inject_xrun, slip block at [1.25s + 48000 .. 1.25s + 96000) by 12 samples
            double t_eff = t;
            if (inject_xrun && i >= 60000 && i < 108000) {
                t_eff = static_cast<double>(i + 12) / fs;
            }
            double val = 3000.0 * std::sin(2.0 * M_PI * 1640.0 * t_eff)
                       + 949.0 * std::sin(2.0 * M_PI * 2016.0 * t_eff)
                       + imd_amp * std::sin(2.0 * M_PI * 1264.0 * t_eff)
                       + noise;
            pcm[i] = static_cast<int16_t>(std::clamp(std::round(val), -32767.0, 32767.0));
        }
        return pcm;
    };

    oae::session::WavAnalysisOptions opts;
    opts.target_hz = 1640.0;
    opts.f2_hz = 2016.0;
    opts.channel = "both";

    // Unaveraged (1.3s -> 1 steady block) vs Coherently averaged (5.5s -> 5 steady blocks, 1 XRUN rejected = 4 used)
    auto short_pcm = make_coupler(1.3, 101u, 0.0, false);
    auto long_pcm_a = make_coupler(5.5, 202u, 0.0, true);
    auto long_pcm_b = make_coupler(5.5, 303u, 0.0, false);
    auto long_pcm_c = make_coupler(5.5, 505u, 0.0, false);

    std::string j_short = oae::session::SessionRunner::analyze_pcm_to_dev_json(short_pcm, fs, opts);
    std::string j_a = oae::session::SessionRunner::analyze_pcm_to_dev_json(long_pcm_a, fs, opts);
    std::string j_b = oae::session::SessionRunner::analyze_pcm_to_dev_json(long_pcm_b, fs, opts);
    std::string j_c = oae::session::SessionRunner::analyze_pcm_to_dev_json(long_pcm_c, fs, opts);

    EXPECT_NE(j_short.find("\"segments_used\": 1"), std::string::npos);
    EXPECT_NE(j_a.find("\"segments_used\": 4"), std::string::npos);
    EXPECT_NE(j_a.find("\"segments_rejected\": 1"), std::string::npos);
    EXPECT_NE(j_b.find("\"segments_used\": 5"), std::string::npos);
    EXPECT_NE(j_c.find("\"segments_used\": 5"), std::string::npos);

    double noise_short = parse_json_number_field(j_short, "noise_db");
    double noise_a = parse_json_number_field(j_a, "noise_db");
    double noise_b = parse_json_number_field(j_b, "noise_db");
    double noise_c = parse_json_number_field(j_c, "noise_db");
    // 4-block and 5-block coherent averaging lower noise_db by ~6-7 dB relative to 1-block
    EXPECT_LT(noise_a, noise_short - 5.0);
    EXPECT_LT(noise_b, noise_short - 6.0);
    // Scaling 4->5 blocks aligns within 0.5 dB, and repeated 5-block runs stay steady within 1.0 dB
    EXPECT_NEAR(noise_a + 10.0 * std::log10(4.0 / 5.0), noise_b, 0.5);
    EXPECT_NEAR(noise_b, noise_c, 1.0);

    double f1_db_a = parse_json_number_field(j_a, "f1_db");
    double f2_db_a = parse_json_number_field(j_a, "f2_db");
    double f1_snr_a = parse_json_number_field(j_a, "f1_snr_db");
    double f2_snr_a = parse_json_number_field(j_a, "f2_snr_db");
    double oae_bin_a = parse_json_number_field(j_a, "oae_bin_db");
    double oae_snr_a = parse_json_number_field(j_a, "oae_snr_db");
    double imd3_a = parse_json_number_field(j_a, "imd3_dbc");

    EXPECT_NEAR(f1_db_a - f2_db_a, 10.0, 0.5);
    EXPECT_GT(f1_snr_a, 50.0);
    EXPECT_GT(f2_snr_a, 40.0);
    EXPECT_NEAR(imd3_a, oae_bin_a - f1_db_a, 0.2);
    EXPECT_LT(oae_snr_a, 7.0);

    // Inject known -60 dBc hardware IMD at 1264 Hz (amp = 3.0 vs 3000) -> visible after 5s coherent avg
    auto imd_pcm = make_coupler(5.5, 404u, 3.0, false);
    std::string j_imd = oae::session::SessionRunner::analyze_pcm_to_dev_json(imd_pcm, fs, opts);
    double imd3_vis = parse_json_number_field(j_imd, "imd3_dbc");
    double oae_snr_vis = parse_json_number_field(j_imd, "oae_snr_db");
    EXPECT_NEAR(imd3_vis, -60.0, 2.0);
    EXPECT_GT(oae_snr_vis, 7.0);
}

#ifndef GTEST_INCLUDE_GTEST_GTEST_H_
int main() {
    return RUN_ALL_TESTS();
}
#endif
