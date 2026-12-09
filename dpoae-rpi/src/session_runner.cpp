#include "oae/session_runner.hpp"
#include "oae/signal_gen.hpp"
#include "oae/calibrator.hpp"
#include <cstring>
#include <fstream>
#include <sstream>
#include <iostream>
#include <chrono>
#include <iomanip>
#include <filesystem>
#include <algorithm>
#include <cmath>

namespace oae {
namespace session {

SessionRunner::SessionRunner(OaeConfig config, audio::IAudioEngine& audio_engine)
    : config_(std::move(config)), audio_engine_(audio_engine) {}

bool SessionRunner::save_wav(const std::string& filepath,
                             std::span<const int16_t> samples,
                             uint32_t sample_rate) {
    std::ofstream out(filepath, std::ios::binary);
    if (!out.is_open()) return false;

    uint32_t num_samples = static_cast<uint32_t>(samples.size());
    uint32_t subchunk2_size = num_samples * 2;
    uint32_t chunk_size = 36 + subchunk2_size;
    uint16_t audio_format = 1; // PCM
    uint16_t num_channels = 1; // Mono
    uint32_t byte_rate = sample_rate * 2;
    uint16_t block_align = 2;
    uint16_t bits_per_sample = 16;

    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&chunk_size), 4);
    out.write("WAVE", 4);

    out.write("fmt ", 4);
    uint32_t subchunk1_size = 16;
    out.write(reinterpret_cast<const char*>(&subchunk1_size), 4);
    out.write(reinterpret_cast<const char*>(&audio_format), 2);
    out.write(reinterpret_cast<const char*>(&num_channels), 2);
    out.write(reinterpret_cast<const char*>(&sample_rate), 4);
    out.write(reinterpret_cast<const char*>(&byte_rate), 4);
    out.write(reinterpret_cast<const char*>(&block_align), 2);
    out.write(reinterpret_cast<const char*>(&bits_per_sample), 2);

    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&subchunk2_size), 4);
    out.write(reinterpret_cast<const char*>(samples.data()), subchunk2_size);

    return true;
}

static uint16_t read_u16_le(const unsigned char* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static uint32_t read_u32_le(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool SessionRunner::load_wav(const std::string& filepath,
                             std::vector<int16_t>& out_samples,
                             uint32_t& out_sample_rate,
                             std::string* error_out) {
    out_samples.clear();
    out_sample_rate = 0;

    std::ifstream in(filepath, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        if (error_out) *error_out = "Unable to open WAV file: " + filepath;
        return false;
    }

    std::streamsize file_size = in.tellg();
    if (file_size < 44) {
        if (error_out) *error_out = "WAV file too small or invalid header.";
        return false;
    }
    if (file_size > 64 * 1024 * 1024) {
        if (error_out) *error_out = "WAV file exceeds 64 MB limit.";
        return false;
    }

    in.seekg(0, std::ios::beg);
    std::vector<unsigned char> buf(static_cast<size_t>(file_size));
    if (!in.read(reinterpret_cast<char*>(buf.data()), file_size)) {
        if (error_out) *error_out = "Failed to read WAV file bytes.";
        return false;
    }

    if (std::memcmp(buf.data(), "RIFF", 4) != 0 || std::memcmp(buf.data() + 8, "WAVE", 4) != 0) {
        if (error_out) *error_out = "Not a valid RIFF/WAVE file.";
        return false;
    }

    bool found_fmt = false;
    bool found_data = false;
    uint16_t audio_format = 0;
    uint16_t num_channels = 0;
    uint32_t sample_rate = 0;
    uint16_t bits_per_sample = 0;
    size_t data_offset = 0;
    uint32_t data_size = 0;

    size_t pos = 12;
    while (pos + 8 <= buf.size()) {
        const unsigned char* hdr = buf.data() + pos;
        uint32_t chunk_size = read_u32_le(hdr + 4);
        size_t payload_pos = pos + 8;
        if (payload_pos > buf.size()) break;
        uint32_t safe_size = static_cast<uint32_t>(std::min<size_t>(chunk_size, buf.size() - payload_pos));

        if (std::memcmp(hdr, "fmt ", 4) == 0 && safe_size >= 16) {
            audio_format = read_u16_le(buf.data() + payload_pos);
            num_channels = read_u16_le(buf.data() + payload_pos + 2);
            sample_rate = read_u32_le(buf.data() + payload_pos + 4);
            bits_per_sample = read_u16_le(buf.data() + payload_pos + 14);
            found_fmt = true;
        } else if (std::memcmp(hdr, "data", 4) == 0) {
            data_offset = payload_pos;
            data_size = safe_size;
            found_data = true;
            break;
        }

        size_t step = 8 + static_cast<size_t>(chunk_size) + (chunk_size & 1u);
        if (step < 8 || pos + step <= pos) break;
        pos += step;
    }

    if (!found_fmt || !found_data) {
        if (error_out) *error_out = "WAV file missing 'fmt ' or 'data' chunk.";
        return false;
    }
    if (audio_format != 1 || bits_per_sample != 16) {
        if (error_out) *error_out = "Only uncompressed 16-bit PCM WAV files are supported.";
        return false;
    }
    if (num_channels == 0 || num_channels > 8 || sample_rate < 8000 || sample_rate > 192000) {
        if (error_out) *error_out = "Unsupported WAV channel count or sample rate.";
        return false;
    }

    size_t bytes_per_frame = static_cast<size_t>(num_channels) * 2;
    size_t total_frames = data_size / bytes_per_frame;
    if (total_frames == 0) {
        if (error_out) *error_out = "WAV 'data' chunk contains zero audio frames.";
        return false;
    }

    out_samples.resize(total_frames);
    const unsigned char* pcm = buf.data() + data_offset;
    for (size_t i = 0; i < total_frames; ++i) {
        int32_t accum = 0;
        for (uint16_t ch = 0; ch < num_channels; ++ch) {
            size_t idx = i * bytes_per_frame + static_cast<size_t>(ch) * 2;
            int16_t val = static_cast<int16_t>(read_u16_le(pcm + idx));
            accum += val;
        }
        out_samples[i] = static_cast<int16_t>(accum / static_cast<int32_t>(num_channels));
    }

    out_sample_rate = sample_rate;
    return true;
}

static std::string escape_json(const std::string& s) {
    std::ostringstream o;
    for (char c : s) {
        if (c == '"') o << "\\\"";
        else if (c == '\\') o << "\\\\";
        else if (c == '\b') o << "\\b";
        else if (c == '\f') o << "\\f";
        else if (c == '\n') o << "\\n";
        else if (c == '\r') o << "\\r";
        else if (c == '\t') o << "\\t";
        else if (static_cast<unsigned char>(c) <= 0x1f) {
            o << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c);
        } else {
            o << c;
        }
    }
    return o.str();
}

std::string SessionSummary::to_json() const {
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"session_id\": \"" << escape_json(session_id) << "\",\n";
    ss << "  \"patient_id\": \"" << escape_json(patient_id) << "\",\n";
    ss << "  \"ear\": \"" << escape_json(ear) << "\",\n";
    ss << "  \"notes\": \"" << escape_json(notes) << "\",\n";
    ss << "  \"timestamp\": \"" << escape_json(timestamp_str) << "\",\n";
    ss << "  \"timestamp_ms\": " << timestamp_ms << ",\n";
    ss << "  \"profile\": \"" << escape_json(profile_name) << "\",\n";
    ss << "  \"verdict\": \"" << escape_json(verdict) << "\",\n";
    ss << "  \"passed_count\": " << passed_count << ",\n";
    ss << "  \"total_active_frequencies\": " << total_active_frequencies << ",\n";
    ss << "  \"noise_check\": \"" << escape_json(noise_check_result) << "\",\n";
    ss << "  \"fit_check_enabled\": " << (fit_check_enabled ? "true" : "false") << ",\n";
    ss << "  \"fit_check_passed\": " << (fit_check_passed ? "true" : "false") << ",\n";
    ss << "  \"vol_calib_enabled\": " << (vol_calib_enabled ? "true" : "false") << ",\n";
    ss << "  \"vol_calib_passed\": " << (vol_calib_passed ? "true" : "false") << ",\n";
    ss << "  \"total_duration_seconds\": " << std::fixed << std::setprecision(2) << total_duration_seconds << ",\n";
    if (!dev_telemetry_file.empty()) {
        ss << "  \"dev_telemetry_file\": \"" << escape_json(dev_telemetry_file) << "\",\n";
    }
    ss << "  \"frequencies\": [\n";

    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        ss << "    {\n";
        ss << "      \"f2\": " << r.f2 << ",\n";
        ss << "      \"f1\": " << r.f1 << ",\n";
        ss << "      \"oae_bin\": " << r.oae_bin << ",\n";
        ss << "      \"imd_bin\": " << r.imd_bin << ",\n";
        ss << "      \"signal_db\": " << std::fixed << std::setprecision(1) << r.signal_db << ",\n";
        ss << "      \"noise_db\": " << std::fixed << std::setprecision(1) << r.noise_db << ",\n";
        ss << "      \"snr_db\": " << std::fixed << std::setprecision(1) << r.snr_db << ",\n";
        ss << "      \"ambient_noise_db\": " << std::fixed << std::setprecision(1) << r.ambient_noise_db << ",\n";
        ss << "      \"segments_used\": " << r.segments_used << ",\n";
        ss << "      \"segments_rejected\": " << r.segments_rejected << ",\n";
        ss << "      \"pass\": " << (r.pass ? "true" : "false") << "\n";
        ss << "    }" << (i + 1 < results.size() ? "," : "") << "\n";
    }

    ss << "  ]\n";
    ss << "}\n";
    return ss.str();
}

SessionSummary SessionRunner::run_session(const std::string& patient_id,
                                         const std::string& ear,
                                         const std::string& output_dir,
                                         bool verbose,
                                         bool json_stream,
                                         const std::string& session_id,
                                         const std::string& notes,
                                         const std::atomic<bool>* stop_flag,
                                         bool dev_telemetry) {
    auto start_time = std::chrono::steady_clock::now();
    uint64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // Timestamp formatting
    std::time_t now_c = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm_buf;
#if defined(_WIN32)
    localtime_s(&tm_buf, &now_c);
#else
    localtime_r(&now_c, &tm_buf);
#endif
    char time_str[64];
    std::strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &tm_buf);

    SessionSummary summary;
    summary.session_id = session_id;
    summary.patient_id = patient_id;
    summary.ear = ear;
    summary.notes = notes;
    summary.timestamp_str = time_str;
    summary.timestamp_ms = now_ms;
    summary.profile_name = config_.active_profile_name;
    summary.fit_check_enabled = config_.fit_check.enabled;
    summary.vol_calib_enabled = config_.vol_calib.enabled;

    auto active_pairs = config_.get_active_pairs();
    summary.total_active_frequencies = static_cast<uint32_t>(active_pairs.size());

    std::string base_filename = patient_id + "-" + ear + "-" + std::to_string(now_ms);

    if (json_stream) {
        std::cout << "{\"event\": \"started\", \"session_id\": \"" << escape_json(session_id)
                  << "\", \"patient_id\": \"" << escape_json(patient_id)
                  << "\", \"ear\": \"" << escape_json(ear)
                  << "\", \"notes\": \"" << escape_json(notes)
                  << "\", \"profile\": \"" << escape_json(config_.active_profile_name)
                  << "\", \"timestamp\": \"" << escape_json(time_str)
                  << "\", \"total_pairs\": " << active_pairs.size() << "}\n" << std::flush;
    } else if (verbose) {
        std::cout << "=========================================================\n";
        std::cout << "           OAE Buds — DPOAE Screening Test               \n";
        std::cout << "=========================================================\n";
        std::cout << "[INFO] Patient ID: " << patient_id << " (" << ear << " ear)\n";
        if (!session_id.empty()) std::cout << "[INFO] Session ID: " << session_id << "\n";
        std::cout << "[INFO] Hardware Profile: " << config_.active_profile_name << "\n";
        std::cout << "[INFO] Timestamp: " << time_str << "\n";
    }

    if (stop_flag && stop_flag->load()) {
        if (json_stream) {
            std::cout << "{\"event\": \"aborted\", \"reason\": \"Stop requested before start\"}\n" << std::flush;
        }
        summary.verdict = "Aborted";
        return summary;
    }

    // 1. Fit Check (optional)
    if (config_.fit_check.enabled) {
        if (json_stream) {
            std::cout << "{\"event\": \"phase_changed\", \"phase\": \"fit_check\"}\n" << std::flush;
        } else if (verbose) {
            std::cout << "[INFO] Running probe seal check (226 Hz tone)...\n";
        }

        calib::FitChecker checker(config_.fit_check, config_.audio.sample_rate);
        auto fit_tone = signal_gen::make_dual_tone(
            config_.fit_check.check_frequency_hz,
            config_.fit_check.check_frequency_hz,
            config_.audio.sample_rate,
            config_.audio.sample_rate / 2, // 0.5s loop
            config_.fit_check.tone_volume,
            config_.fit_check.tone_volume);

        audio_engine_.run_duplex_streaming(fit_tone, [&](std::span<const int16_t> chunk) {
            if (stop_flag && stop_flag->load()) return false;
            bool sealed = checker.process_buffer(chunk);
            return !sealed; // stop streaming when sealed
        });

        summary.fit_check_passed = checker.is_sealed();
        if (json_stream) {
            std::cout << "{\"event\": \"fit_check_result\", \"passed\": "
                      << (summary.fit_check_passed ? "true" : "false") << "}\n" << std::flush;
        } else if (verbose) {
            std::cout << "[INFO] Probe fit check: " << (summary.fit_check_passed ? "SEALED (Pass)" : "NOT SEALED") << "\n";
        }
    }

    if (stop_flag && stop_flag->load()) {
        if (json_stream) {
            std::cout << "{\"event\": \"aborted\", \"reason\": \"Stop requested during fit check\"}\n" << std::flush;
        }
        summary.verdict = "Aborted";
        return summary;
    }

    // 2. Volume Calibration (optional)
    if (config_.vol_calib.enabled) {
        if (json_stream) {
            std::cout << "{\"event\": \"phase_changed\", \"phase\": \"vol_calib\"}\n" << std::flush;
        } else if (verbose) {
            std::cout << "[INFO] Running in-ear volume calibration...\n";
        }

        auto calib_seq = signal_gen::make_calib_sequence(config_, config_.active_profile());
        size_t rx_len = (calib_seq.size() / 2) + static_cast<size_t>(config_.audio.sample_rate * config_.vol_calib.pad_duration_seconds);
        std::vector<int16_t> rx_calib(rx_len);

        audio_engine_.run_duplex_fixed(calib_seq, rx_calib);

        auto calib_res = calib::Calibrator::calibrate(rx_calib, config_, config_.profiles[config_.active_profile_name]);
        summary.vol_calib_passed = calib_res.success;
        if (json_stream) {
            std::cout << "{\"event\": \"vol_calib_result\", \"passed\": "
                      << (calib_res.success ? "true" : "false")
                      << ", \"chirp_latency_ms\": " << std::fixed << std::setprecision(1) << calib_res.chirp_latency_ms << "}\n" << std::flush;
        } else if (verbose) {
            std::cout << "[INFO] Chirp onset detected at sample: " << calib_res.chirp_onset_sample
                      << " (" << std::fixed << std::setprecision(1) << calib_res.chirp_latency_ms << " ms latency)\n";
        }
    }

    if (stop_flag && stop_flag->load()) {
        if (json_stream) {
            std::cout << "{\"event\": \"aborted\", \"reason\": \"Stop requested during calibration\"}\n" << std::flush;
        }
        summary.verdict = "Aborted";
        return summary;
    }

    // 3. Measure Active Frequency Pairs
    if (json_stream) {
        std::cout << "{\"event\": \"phase_changed\", \"phase\": \"frequency_sweep\"}\n" << std::flush;
    }

    uint32_t fs = config_.audio.sample_rate;
    uint32_t test_duration_sec = config_.test.constant_tone_seconds;
    uint32_t total_samples = test_duration_sec * fs; // e.g. 5 * 48000 = 240,000

    if (!output_dir.empty()) {
        std::filesystem::create_directories(output_dir);
    }

    struct DevPairTelemetry {
        size_t pair_index = 0;
        dsp::DpoaeResult result;
        dsp::AudioHealthMetrics health;
        dsp::DecimatedSpectrum spectrum;
        dsp::WaveformEnvelope waveform;
        double f1_db = 0.0;
        double f2_db = 0.0;
        double f1_snr_db = 0.0;
        double f2_snr_db = 0.0;
        double oae_bin_db = 0.0;
        double oae_snr_db = 0.0;
        double imd3_dbc = 0.0;
        double imd_db = 0.0;
        std::string wav_file;
    };
    std::vector<DevPairTelemetry> dev_pairs;

    auto bin_power_db = [](const std::vector<double>& pwr, uint32_t bin) -> double {
        if (bin < pwr.size()) {
            double lobe = pwr[bin];
            if (bin > 0) lobe += pwr[bin - 1];
            if (bin + 1 < pwr.size()) lobe += pwr[bin + 1];
            return 10.0 * std::log10(std::max(lobe, 1e-12));
        }
        return 0.0;
    };

    for (size_t i = 0; i < active_pairs.size(); ++i) {
        if (stop_flag && stop_flag->load()) {
            if (json_stream) {
                std::cout << "{\"event\": \"aborted\", \"reason\": \"Stop requested during sweep\"}\n" << std::flush;
            }
            summary.verdict = "Aborted";
            return summary;
        }

        const auto& pair = active_pairs[i];
        if (json_stream) {
            std::cout << "{\"event\": \"frequency_measuring\", \"pair_index\": " << (i + 1)
                      << ", \"total_pairs\": " << active_pairs.size()
                      << ", \"f1\": " << pair.f1
                      << ", \"f2\": " << pair.f2 << "}\n" << std::flush;
        } else if (verbose) {
            std::cout << "[INFO] Measuring Pair [" << (i + 1) << "/" << active_pairs.size()
                      << "]: f1=" << pair.f1 << " Hz, f2=" << pair.f2 << " Hz (" << test_duration_sec << " s)...\n";
        }

        double v3a = 0.15;
        double v3b = 0.05;
        const auto& prof = config_.active_profile();
        auto it_a = prof.vol3.find(pair.f1);
        if (it_a != prof.vol3.end()) v3a = it_a->second;
        auto it_b = prof.vol3.find(pair.f2);
        if (it_b != prof.vol3.end()) v3b = it_b->second;

        auto tx_stereo = signal_gen::make_dual_tone(pair.f1, pair.f2, fs, total_samples, v3a, v3b);
        std::vector<int16_t> rx_mono(total_samples);

        audio_engine_.run_duplex_fixed(tx_stereo, rx_mono);

        if (stop_flag && stop_flag->load()) {
            if (json_stream) {
                std::cout << "{\"event\": \"aborted\", \"reason\": \"Stop requested during sweep\"}\n" << std::flush;
            }
            summary.verdict = "Aborted";
            return summary;
        }

        // Save raw WAV file
        std::string saved_wav_path;
        if (!output_dir.empty()) {
            saved_wav_path = output_dir + "/" + base_filename + "-" + std::to_string(pair.f2) + ".wav";
            save_wav(saved_wav_path, rx_mono, fs);
        }

        // Process DPOAE response
        std::vector<double> spec_power;
        auto dpoae_res = dsp::process_frequency_pair(
            rx_mono, pair, config_, dev_telemetry ? &spec_power : nullptr);
        summary.results.push_back(dpoae_res);

        if (dpoae_res.pass) {
            summary.passed_count++;
        }

        if (dev_telemetry) {
            DevPairTelemetry dev_item;
            dev_item.pair_index = i + 1;
            dev_item.result = dpoae_res;
            dev_item.health = dsp::compute_audio_health(rx_mono);
            dev_item.spectrum = dsp::decimate_spectrum_db(spec_power, fs, 500.0, 6000.0, 512);
            dev_item.waveform = dsp::compute_waveform_envelope(rx_mono, 500);
            auto f1_res = dsp::calc_snr(spec_power, fs, pair.f1);
            auto f2_res = dsp::calc_snr(spec_power, fs, pair.f2);
            auto oae_res = dsp::calc_snr(spec_power, fs, pair.oae_bin);
            dev_item.f1_db = f1_res.signal_db;
            dev_item.f1_snr_db = f1_res.snr_db;
            dev_item.f2_db = f2_res.signal_db;
            dev_item.f2_snr_db = f2_res.snr_db;
            dev_item.oae_bin_db = oae_res.signal_db;
            dev_item.oae_snr_db = oae_res.snr_db;
            dev_item.imd3_dbc = oae_res.signal_db - f1_res.signal_db;
            dev_item.imd_db = bin_power_db(spec_power, pair.imd_bin);
            dev_item.wav_file = saved_wav_path;

            if (json_stream) {
                std::cout << "{\"event\": \"dev_telemetry\", \"pair_index\": " << dev_item.pair_index
                          << ", \"f1\": " << pair.f1
                          << ", \"f2\": " << pair.f2
                          << ", \"peak_dbfs\": " << std::fixed << std::setprecision(1) << dev_item.health.peak_dbfs
                          << ", \"rms_dbfs\": " << std::fixed << std::setprecision(1) << dev_item.health.rms_dbfs
                          << ", \"clipped_samples\": " << dev_item.health.clipped_samples << "}\n" << std::flush;
            }
            dev_pairs.push_back(std::move(dev_item));
        }

        if (json_stream) {
            std::cout << "{\"event\": \"artifact_status\", \"pair_index\": " << (i + 1)
                      << ", \"segments_accepted\": " << dpoae_res.segments_used
                      << ", \"segments_rejected\": " << dpoae_res.segments_rejected
                      << ", \"status\": \"" << (dpoae_res.segments_rejected > 0 ? "artifact_retry" : "clear") << "\"}\n" << std::flush;

            std::cout << "{\"event\": \"frequency_result\", \"pair_index\": " << (i + 1)
                      << ", \"f1\": " << pair.f1
                      << ", \"f2\": " << pair.f2
                      << ", \"oae_bin\": " << dpoae_res.oae_bin
                      << ", \"signal_db\": " << std::fixed << std::setprecision(1) << dpoae_res.signal_db
                      << ", \"noise_db\": " << std::fixed << std::setprecision(1) << dpoae_res.noise_db
                      << ", \"snr_db\": " << std::fixed << std::setprecision(1) << dpoae_res.snr_db
                      << ", \"pass\": " << (dpoae_res.pass ? "true" : "false") << "}\n" << std::flush;
        } else if (verbose) {
            std::cout << "       -> Signal: " << std::fixed << std::setprecision(1) << dpoae_res.signal_db << " dB | "
                      << "Noise: " << dpoae_res.noise_db << " dB | "
                      << "SNR: " << dpoae_res.snr_db << " dB | "
                      << "Result: " << (dpoae_res.pass ? "PASS" : "FAIL") << "\n";
        }
    }

    // 4. Evaluate Pass / Refer
    summary.verdict = (summary.passed_count >= config_.test.pass_rule_min_frequencies) ? "Pass" : "Refer";

    // 5. Evaluate Noise Floor Thresholds
    int noisy_count = 0;
    for (size_t i = 0; i < summary.results.size() && i < config_.noise_thresholds.size(); ++i) {
        if (summary.results[i].noise_db >= config_.noise_thresholds[i]) {
            noisy_count++;
        }
    }
    summary.noise_check_result = (noisy_count >= 3) ? "retry" : "noise-pass";

    auto end_time = std::chrono::steady_clock::now();
    summary.total_duration_seconds = std::chrono::duration<double>(end_time - start_time).count();

    // 5b. Write Dev Telemetry Sidecar JSON (if enabled)
    std::string saved_dev_path;
    if (dev_telemetry && !output_dir.empty()) {
        saved_dev_path = output_dir + "/" + base_filename + "-dev.json";
        std::ofstream dev_out(saved_dev_path);
        if (dev_out.is_open()) {
            dev_out << "{\n";
            dev_out << "  \"session_id\": \"" << escape_json(session_id) << "\",\n";
            dev_out << "  \"patient_id\": \"" << escape_json(patient_id) << "\",\n";
            dev_out << "  \"ear\": \"" << escape_json(ear) << "\",\n";
            dev_out << "  \"sample_rate\": " << fs << ",\n";
            dev_out << "  \"pairs\": [\n";
            for (size_t p = 0; p < dev_pairs.size(); ++p) {
                const auto& dp = dev_pairs[p];
                dev_out << "    {\n";
                dev_out << "      \"pair_index\": " << dp.pair_index << ",\n";
                dev_out << "      \"f1\": " << dp.result.f1 << ",\n";
                dev_out << "      \"f2\": " << dp.result.f2 << ",\n";
                dev_out << "      \"oae_bin\": " << dp.result.oae_bin << ",\n";
                dev_out << "      \"imd_bin\": " << dp.result.imd_bin << ",\n";
                dev_out << "      \"signal_db\": " << std::fixed << std::setprecision(1) << dp.result.signal_db << ",\n";
                dev_out << "      \"noise_db\": " << std::fixed << std::setprecision(1) << dp.result.noise_db << ",\n";
                dev_out << "      \"snr_db\": " << std::fixed << std::setprecision(1) << dp.result.snr_db << ",\n";
                dev_out << "      \"f1_db\": " << std::fixed << std::setprecision(1) << dp.f1_db << ",\n";
                dev_out << "      \"f2_db\": " << std::fixed << std::setprecision(1) << dp.f2_db << ",\n";
                dev_out << "      \"f1_snr_db\": " << std::fixed << std::setprecision(1) << dp.f1_snr_db << ",\n";
                dev_out << "      \"f2_snr_db\": " << std::fixed << std::setprecision(1) << dp.f2_snr_db << ",\n";
                dev_out << "      \"oae_bin_db\": " << std::fixed << std::setprecision(1) << dp.oae_bin_db << ",\n";
                dev_out << "      \"oae_snr_db\": " << std::fixed << std::setprecision(1) << dp.oae_snr_db << ",\n";
                dev_out << "      \"imd3_dbc\": " << std::fixed << std::setprecision(1) << dp.imd3_dbc << ",\n";
                dev_out << "      \"imd_db\": " << std::fixed << std::setprecision(1) << dp.imd_db << ",\n";
                dev_out << "      \"segments_used\": " << dp.result.segments_used << ",\n";
                dev_out << "      \"segments_rejected\": " << dp.result.segments_rejected << ",\n";
                dev_out << "      \"peak_dbfs\": " << std::fixed << std::setprecision(1) << dp.health.peak_dbfs << ",\n";
                dev_out << "      \"rms_dbfs\": " << std::fixed << std::setprecision(1) << dp.health.rms_dbfs << ",\n";
                dev_out << "      \"clipped_samples\": " << dp.health.clipped_samples << ",\n";
                dev_out << "      \"wav_file\": \"" << escape_json(dp.wav_file) << "\",\n";
                dev_out << "      \"spectrum\": {\n";
                dev_out << "        \"freqs_hz\": [";
                for (size_t k = 0; k < dp.spectrum.freqs_hz.size(); ++k) {
                    dev_out << std::fixed << std::setprecision(1) << dp.spectrum.freqs_hz[k]
                            << (k + 1 < dp.spectrum.freqs_hz.size() ? ", " : "");
                }
                dev_out << "],\n        \"magnitudes_db\": [";
                for (size_t k = 0; k < dp.spectrum.magnitudes_db.size(); ++k) {
                    dev_out << std::fixed << std::setprecision(1) << dp.spectrum.magnitudes_db[k]
                            << (k + 1 < dp.spectrum.magnitudes_db.size() ? ", " : "");
                }
                dev_out << "]\n      },\n      \"waveform\": {\n        \"min\": [";
                for (size_t k = 0; k < dp.waveform.min_vals.size(); ++k) {
                    dev_out << dp.waveform.min_vals[k] << (k + 1 < dp.waveform.min_vals.size() ? ", " : "");
                }
                dev_out << "],\n        \"max\": [";
                for (size_t k = 0; k < dp.waveform.max_vals.size(); ++k) {
                    dev_out << dp.waveform.max_vals[k] << (k + 1 < dp.waveform.max_vals.size() ? ", " : "");
                }
                dev_out << "]\n      }\n    }" << (p + 1 < dev_pairs.size() ? "," : "") << "\n";
            }
            dev_out << "  ]\n}\n";
            summary.dev_telemetry_file = saved_dev_path;
        }
    }

    // 6. Save JSON report
    std::string saved_json_path = "";
    if (!output_dir.empty()) {
        saved_json_path = output_dir + "/" + base_filename + ".json";
        std::ofstream json_out(saved_json_path);
        if (json_out.is_open()) {
            json_out << summary.to_json();
            if (verbose && !json_stream) std::cout << "[INFO] Results saved to: " << saved_json_path << "\n";
        }
    }

    if (json_stream) {
        std::cout << "{\"event\": \"completed\", \"session_id\": \"" << escape_json(session_id)
                  << "\", \"patient_id\": \"" << escape_json(patient_id)
                  << "\", \"ear\": \"" << escape_json(ear)
                  << "\", \"verdict\": \"" << escape_json(summary.verdict)
                  << "\", \"passed_count\": " << summary.passed_count
                  << ", \"total_active_frequencies\": " << summary.total_active_frequencies
                  << ", \"duration_seconds\": " << std::fixed << std::setprecision(2) << summary.total_duration_seconds
                  << ", \"json_file\": \"" << escape_json(saved_json_path) << "\"";
        if (!saved_dev_path.empty()) {
            std::cout << ", \"dev_file\": \"" << escape_json(saved_dev_path) << "\"";
        }
        std::cout << "}\n" << std::flush;
    } else if (verbose) {
        std::cout << "=========================================================\n";
        std::cout << "[FINAL RESULT] Verdict: " << summary.verdict
                  << " (" << summary.passed_count << "/" << summary.total_active_frequencies << " passed) | "
                  << "Noise check: " << summary.noise_check_result << "\n";
        std::cout << "=========================================================\n";
    }

    return summary;
}

std::string ToneTestResult::to_json_line() const {
    std::ostringstream ss;
    ss << "{\"event\": \"tone_test_result\""
       << ", \"channel\": \"" << escape_json(channel) << "\""
       << ", \"target_hz\": " << std::fixed << std::setprecision(1) << target_hz;
    if (f2_hz > 0.0) {
        ss << ", \"f2_hz\": " << std::fixed << std::setprecision(1) << f2_hz;
    } else {
        ss << ", \"f2_hz\": null";
    }
    ss << ", \"amplitude_requested\": " << std::fixed << std::setprecision(3) << amplitude_requested
       << ", \"amplitude_applied\": " << std::fixed << std::setprecision(3) << amplitude_applied
       << ", \"duration_s\": " << std::fixed << std::setprecision(2) << duration_s
       << ", \"measured_peak_hz\": " << std::fixed << std::setprecision(1) << measured_peak_hz
       << ", \"rms_dbfs\": " << std::fixed << std::setprecision(1) << rms_dbfs
       << ", \"peak_dbfs\": " << std::fixed << std::setprecision(1) << peak_dbfs
       << ", \"clipped_samples\": " << clipped_samples
       << ", \"latency_ms\": " << std::fixed << std::setprecision(1) << latency_ms
       << ", \"snr_db\": " << std::fixed << std::setprecision(1) << snr_db
       << ", \"thd_percent\": " << std::fixed << std::setprecision(2) << thd_percent
       << ", \"wav_file\": \"" << escape_json(wav_file) << "\"";
    if (!dev_telemetry_file.empty()) {
        ss << ", \"dev_file\": \"" << escape_json(dev_telemetry_file) << "\"";
    }
    ss << "}";
    return ss.str();
}

static size_t find_steady_state_offset(std::span<const int16_t> samples, uint32_t fs) {
    if (samples.size() <= fs || fs == 0) {
        return 0;
    }

    size_t max_offset = samples.size() - fs;
    size_t min_skip = std::min(max_offset, static_cast<size_t>(std::round(0.25 * static_cast<double>(fs))));

    // Detect tone onset across 10 ms chunks and advance by 50 ms settling margin without ever slicing < fs samples.
    size_t chunk_len = std::max<size_t>(1, fs / 100);
    double max_rms = 0.0;
    for (size_t pos = 0; pos + chunk_len <= samples.size(); pos += chunk_len) {
        double sum_sq = 0.0;
        for (size_t j = 0; j < chunk_len; ++j) {
            double v = static_cast<double>(samples[pos + j]);
            sum_sq += v * v;
        }
        double rms = std::sqrt(sum_sq / static_cast<double>(chunk_len));
        if (rms > max_rms) max_rms = rms;
    }

    size_t onset_skip = 0;
    if (max_rms > 10.0) {
        double thresh = 0.1 * max_rms;
        for (size_t pos = 0; pos + chunk_len <= samples.size(); pos += chunk_len) {
            double sum_sq = 0.0;
            for (size_t j = 0; j < chunk_len; ++j) {
                double v = static_cast<double>(samples[pos + j]);
                sum_sq += v * v;
            }
            double rms = std::sqrt(sum_sq / static_cast<double>(chunk_len));
            if (rms >= thresh) {
                onset_skip = pos + static_cast<size_t>(std::round(0.05 * static_cast<double>(fs)));
                break;
            }
        }
    }

    return std::min(max_offset, std::max(min_skip, onset_skip));
}

static std::vector<double> compute_bench_power_spectrum(std::span<const int16_t> samples, uint32_t fs) {
    if (samples.empty() || fs == 0) {
        return {};
    }

    size_t half_n = static_cast<size_t>(fs) / 2 + 1;

    if (samples.size() < fs) {
        // Short (<1s) external WAV fallback: Hann-window the captured samples before zero-padding to 1 Hz bin resolution.
        std::vector<double> fft_in(fs, 0.0);
        constexpr double kHannRmsNorm = 1.632993161855452; // std::sqrt(8.0 / 3.0)
        for (size_t i = 0; i < samples.size(); ++i) {
            double w = (samples.size() > 1)
                ? 0.5 * (1.0 - std::cos((2.0 * M_PI * static_cast<double>(i)) / static_cast<double>(samples.size())))
                : 1.0;
            fft_in[i] = static_cast<double>(samples[i]) * w * kHannRmsNorm;
        }
        return dsp::compute_power_spectrum(fft_in);
    }

    size_t offset = find_steady_state_offset(samples, fs);
    size_t num_blocks = std::max<size_t>(1, (samples.size() - offset) / fs);
    std::vector<double> avg_power(half_n, 0.0);

    for (size_t blk = 0; blk < num_blocks; ++blk) {
        std::vector<double> slice(fs);
        size_t start = offset + blk * fs;
        for (size_t i = 0; i < fs; ++i) {
            slice[i] = static_cast<double>(samples[start + i]);
        }
        auto block_pwr = dsp::compute_hann_power_spectrum(slice);
        for (size_t b = 0; b < half_n && b < block_pwr.size(); ++b) {
            avg_power[b] += block_pwr[b] / static_cast<double>(num_blocks);
        }
    }
    return avg_power;
}

std::string SessionRunner::analyze_pcm_to_dev_json(std::span<const int16_t> samples,
                                                   uint32_t sample_rate,
                                                   const WavAnalysisOptions& opts,
                                                   double* out_peak_hz,
                                                   double* out_snr_db,
                                                   double* out_thd_percent) {
    uint32_t fs = (sample_rate > 0) ? sample_rate : 48000;
    auto health = dsp::compute_audio_health(samples);
    auto waveform = dsp::compute_waveform_envelope(samples, 500);
    auto spec_power = compute_bench_power_spectrum(samples, fs);

    auto lobe_power = [](const std::vector<double>& pwr, uint32_t bin) -> double {
        if (bin >= pwr.size()) return 0.0;
        double sum = pwr[bin];
        if (bin > 0) sum += pwr[bin - 1];
        if (bin + 1 < pwr.size()) sum += pwr[bin + 1];
        return sum;
    };

    auto bin_power_db = [&](const std::vector<double>& pwr, uint32_t bin) -> double {
        if (bin < pwr.size()) {
            return 10.0 * std::log10(std::max(lobe_power(pwr, bin), 1e-12));
        }
        return -120.0;
    };

    uint32_t nyquist_bin = static_cast<uint32_t>(spec_power.size() > 1 ? spec_power.size() - 1 : 0);
    uint32_t best_bin = 0;
    double best_pwr = -1.0;
    for (uint32_t b = 50; b <= nyquist_bin; ++b) {
        if (spec_power[b] > best_pwr) {
            best_pwr = spec_power[b];
            best_bin = b;
        }
    }
    double measured_peak_hz = static_cast<double>(best_bin);

    auto clamp_bin = [&](double hz) -> uint32_t {
        return static_cast<uint32_t>(std::clamp<long long>(
            std::llround(hz), 1LL, std::max<long long>(1LL, nyquist_bin)));
    };
    auto is_harmonic_pair = [](uint32_t a, uint32_t b) -> bool {
        uint32_t lo = std::min(a, b);
        uint32_t hi = std::max(a, b);
        if (lo == 0) return false;
        for (uint32_t k = 2; k <= 6; ++k) {
            uint32_t harm = k * lo;
            if (hi >= harm - 5 && hi <= harm + 5) return true;
        }
        return false;
    };

    bool is_dual_tone = false;
    uint32_t f1 = 1000;
    uint32_t f2 = 0;

    if (opts.target_hz > 0.0 && opts.f2_hz > 0.0) {
        f1 = clamp_bin(opts.target_hz);
        f2 = clamp_bin(opts.f2_hz);
        is_dual_tone = (f1 != f2);
        if (!is_dual_tone) f2 = 0;
    } else if (opts.f2_hz > 0.0) {
        uint32_t a = (best_bin > 0) ? best_bin : std::min<uint32_t>(1000u, std::max<uint32_t>(1u, nyquist_bin));
        uint32_t b = clamp_bin(opts.f2_hz);
        if (a != b) {
            is_dual_tone = true;
            f1 = std::min(a, b);
            f2 = std::max(a, b);
        } else {
            f1 = a;
        }
    } else if (opts.target_hz > 0.0) {
        f1 = clamp_bin(opts.target_hz);
    } else {
        f1 = (best_bin > 0) ? best_bin : std::min<uint32_t>(1000u, std::max<uint32_t>(1u, nyquist_bin));
        if (best_bin > 0 && best_pwr > 0.0) {
            uint32_t second_bin = 0;
            double second_pwr = -1.0;
            double min_rel_pwr = best_pwr * 0.01; // within -20 dB of primary peak
            for (uint32_t b = 150; b <= nyquist_bin; ++b) {
                long long diff = static_cast<long long>(b) - static_cast<long long>(best_bin);
                if (std::abs(diff) <= 15) continue;
                if (spec_power[b] < min_rel_pwr || spec_power[b] <= second_pwr) continue;
                if (is_harmonic_pair(best_bin, b)) continue;
                second_pwr = spec_power[b];
                second_bin = b;
            }
            if (second_bin > 0 &&
                dsp::calc_snr(spec_power, fs, best_bin).snr_db >= 15.0 &&
                dsp::calc_snr(spec_power, fs, second_bin).snr_db >= 15.0) {
                is_dual_tone = true;
                f1 = std::min(best_bin, second_bin);
                f2 = std::max(best_bin, second_bin);
            }
        }
    }

    uint32_t oae_bin = 0;
    uint32_t imd_bin = 0;
    uint32_t h2_bin = 0;
    uint32_t h3_bin = 0;
    double signal_db = 0.0;
    double noise_db = 0.0;
    double snr_db = 0.0;
    double f1_db = -120.0;
    double f2_db = -120.0;
    double f1_snr_db = 0.0;
    double f2_snr_db = 0.0;
    double oae_bin_db = -120.0;
    double oae_snr_db = 0.0;
    double imd3_dbc = 0.0;
    double imd_db = -120.0;
    double h2_db = -120.0;
    double h3_db = -120.0;
    double thd_percent = 0.0;
    uint32_t segments_used = 1;
    uint32_t segments_rejected = 0;
    bool eval_pass = false;

    if (is_dual_tone) {
        oae_bin = (2u * f1 > f2 && (2u * f1 - f2) <= nyquist_bin) ? (2u * f1 - f2) : 0u;
        imd_bin = (2u * f2 > f1 && (2u * f2 - f1) <= nyquist_bin) ? (2u * f2 - f1) : 0u;
    }

    if (opts.apply_dsp_filters && !samples.empty()) {
        OaeConfig eval_cfg;
        eval_cfg.audio.sample_rate = fs;
        eval_cfg.audio.process_window_length_factor = 1.0;
        if (samples.size() >= static_cast<size_t>(fs) * 3) {
            eval_cfg.audio.init_signal_trim_factor = 1.0;
        } else if (samples.size() > static_cast<size_t>(fs) + static_cast<size_t>(fs) / 5) {
            eval_cfg.audio.init_signal_trim_factor = 0.1;
        } else {
            eval_cfg.audio.init_signal_trim_factor = 0.0;
        }
        eval_cfg.artifact.enabled = true;
        eval_cfg.artifact.amp_threshold = std::max<int32_t>(1, opts.amp_threshold);
        eval_cfg.artifact.art_threshold_db = std::max(0.5, opts.art_threshold_db);
        eval_cfg.artifact.snr_floor_db = opts.snr_floor_db;
        eval_cfg.artifact.imd_threshold = is_dual_tone ? 200.0 : 1e9;
        eval_cfg.test.snr_threshold_db = opts.snr_threshold_db;

        FrequencyPair eval_pair;
        eval_pair.f1 = f1;
        eval_pair.f2 = f2;
        eval_pair.oae_bin = (is_dual_tone && oae_bin > 0) ? oae_bin : f1;
        eval_pair.imd_bin = (is_dual_tone && imd_bin > 0) ? imd_bin : 0;

        size_t trim_samples = eval_cfg.audio.init_trim_length();
        size_t min_len = trim_samples + static_cast<size_t>(fs) + 1;
        std::vector<int16_t> padded;
        std::span<const int16_t> eval_span = samples;
        if (samples.size() < min_len) {
            padded.assign(min_len, 0);
            std::copy(samples.begin(), samples.end(), padded.begin());
            eval_span = padded;
        }

        std::vector<double> filtered_spec;
        auto eval_res = dsp::process_frequency_pair(eval_span, eval_pair, eval_cfg, &filtered_spec);
        if (!filtered_spec.empty()) {
            spec_power = std::move(filtered_spec);
        }
        signal_db = eval_res.signal_db;
        noise_db = eval_res.noise_db;
        snr_db = eval_res.snr_db;
        segments_used = eval_res.segments_used;
        segments_rejected = eval_res.segments_rejected;
        eval_pass = eval_res.pass;
    } else {
        if (samples.size() >= fs) {
            size_t offset = find_steady_state_offset(samples, fs);
            dsp::CoherentAverageOptions coh_opts;
            coh_opts.sample_rate = fs;
            coh_opts.seglen = fs;
            coh_opts.lock_freq_hz = f1;
            coh_opts.target_clean_blocks = 0; // Coherently average all steady-state 1.0 s blocks
            coh_opts.enable_artifact_filter = false;
            coh_opts.enable_phase_lock = true;

            auto coh = dsp::coherent_average_blocks(samples.subspan(offset), coh_opts);
            if (!coh.spec_power.empty()) {
                spec_power = std::move(coh.spec_power);
                segments_used = coh.segments_used;
                segments_rejected = coh.segments_rejected;
            }
        }

        auto snr_res = dsp::calc_snr(
            spec_power, fs, (is_dual_tone && oae_bin > 0) ? oae_bin : f1);
        signal_db = snr_res.signal_db;
        noise_db = snr_res.noise_db;
        snr_db = snr_res.snr_db;
    }

    if (is_dual_tone) {
        auto calc_f1 = dsp::calc_snr(spec_power, fs, f1);
        auto calc_f2 = dsp::calc_snr(spec_power, fs, f2);
        f1_db = calc_f1.signal_db;
        f1_snr_db = calc_f1.snr_db;
        f2_db = calc_f2.signal_db;
        f2_snr_db = calc_f2.snr_db;
        if (oae_bin > 0) {
            auto calc_oae = dsp::calc_snr(spec_power, fs, oae_bin);
            oae_bin_db = calc_oae.signal_db;
            oae_snr_db = calc_oae.snr_db;
            imd3_dbc = oae_bin_db - f1_db;
            if (!opts.apply_dsp_filters) {
                noise_db = calc_oae.noise_db;
                snr_db = oae_snr_db;
            }
        }
        imd_db = (imd_bin > 0) ? bin_power_db(spec_power, imd_bin) : -120.0;
    } else {
        auto calc_f1 = dsp::calc_snr(spec_power, fs, f1);
        f1_db = calc_f1.signal_db;
        f1_snr_db = calc_f1.snr_db;
        if (2u * f1 <= nyquist_bin) {
            h2_bin = 2u * f1;
            h2_db = bin_power_db(spec_power, h2_bin);
        }
        if (3u * f1 <= nyquist_bin) {
            h3_bin = 3u * f1;
            h3_db = bin_power_db(spec_power, h3_bin);
        }

        double fund_pwr = lobe_power(spec_power, f1);
        if (fund_pwr > 1e-6) {
            double harm_sum = 0.0;
            for (uint32_t k = 2; k <= 5; ++k) {
                uint32_t hk = k * f1;
                if (hk <= nyquist_bin && hk < spec_power.size()) {
                    harm_sum += lobe_power(spec_power, hk);
                }
            }
            thd_percent = std::min(999.9, 100.0 * std::sqrt(harm_sum / fund_pwr));
        }
    }

    double max_interest_hz = static_cast<double>(std::max({f1, f2, h3_bin, best_bin}));
    double max_hz = std::min(static_cast<double>(fs) / 2.0, std::max(10000.0, max_interest_hz * 1.15));
    double min_hz = std::min(50.0, max_hz * 0.1);
    auto spectrum = dsp::decimate_spectrum_db(spec_power, fs, min_hz, max_hz, 512);

    if (out_peak_hz) *out_peak_hz = measured_peak_hz;
    if (out_snr_db) *out_snr_db = snr_db;
    if (out_thd_percent) *out_thd_percent = thd_percent;

    std::string run_type = opts.latency_ms >= 0.0 ? "tone_test" : "wav_analysis";
    std::string patient_label = opts.label;
    if (patient_label.empty()) {
        std::ostringstream lbl;
        if (run_type == "tone_test") {
            lbl << "Tone Test " << std::fixed << std::setprecision(0) << f1;
            if (is_dual_tone) lbl << "+" << f2;
            lbl << " Hz";
        } else {
            lbl << "WAV Analysis " << std::fixed << std::setprecision(0) << measured_peak_hz << " Hz";
        }
        patient_label = lbl.str();
    }

    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"run_type\": \"" << escape_json(run_type) << "\",\n";
    ss << "  \"session_id\": \"" << escape_json(run_type) << "\",\n";
    ss << "  \"patient_id\": \"" << escape_json(patient_label) << "\",\n";
    ss << "  \"ear\": \"" << escape_json(opts.channel) << "\",\n";
    ss << "  \"sample_rate\": " << fs << ",\n";
    ss << "  \"pairs\": [\n";
    ss << "    {\n";
    ss << "      \"pair_index\": 1,\n";
    ss << "      \"analysis_mode\": \"" << (is_dual_tone ? "dual_tone" : "single_tone") << "\",\n";
    ss << "      \"f1\": " << f1 << ",\n";
    ss << "      \"f2\": " << f2 << ",\n";
    ss << "      \"oae_bin\": " << oae_bin << ",\n";
    ss << "      \"imd_bin\": " << imd_bin << ",\n";
    ss << "      \"h2_bin\": " << h2_bin << ",\n";
    ss << "      \"h3_bin\": " << h3_bin << ",\n";
    ss << "      \"measured_peak_hz\": " << std::fixed << std::setprecision(1) << measured_peak_hz << ",\n";
    ss << "      \"signal_db\": " << std::fixed << std::setprecision(1) << signal_db << ",\n";
    ss << "      \"noise_db\": " << std::fixed << std::setprecision(1) << noise_db << ",\n";
    ss << "      \"snr_db\": " << std::fixed << std::setprecision(1) << snr_db << ",\n";
    ss << "      \"f1_db\": " << std::fixed << std::setprecision(1) << f1_db << ",\n";
    ss << "      \"f2_db\": " << std::fixed << std::setprecision(1) << f2_db << ",\n";
    ss << "      \"f1_snr_db\": " << std::fixed << std::setprecision(1) << f1_snr_db << ",\n";
    ss << "      \"f2_snr_db\": " << std::fixed << std::setprecision(1) << f2_snr_db << ",\n";
    ss << "      \"oae_bin_db\": " << std::fixed << std::setprecision(1) << oae_bin_db << ",\n";
    ss << "      \"oae_snr_db\": " << std::fixed << std::setprecision(1) << oae_snr_db << ",\n";
    ss << "      \"imd3_dbc\": " << std::fixed << std::setprecision(1) << imd3_dbc << ",\n";
    ss << "      \"imd_db\": " << std::fixed << std::setprecision(1) << imd_db << ",\n";
    ss << "      \"h2_db\": " << std::fixed << std::setprecision(1) << h2_db << ",\n";
    ss << "      \"h3_db\": " << std::fixed << std::setprecision(1) << h3_db << ",\n";
    ss << "      \"thd_percent\": " << std::fixed << std::setprecision(2) << thd_percent << ",\n";
    if (opts.latency_ms >= 0.0) {
        ss << "      \"latency_ms\": " << std::fixed << std::setprecision(1) << opts.latency_ms << ",\n";
    }
    if (opts.amplitude_applied >= 0.0) {
        ss << "      \"amplitude_applied\": " << std::fixed << std::setprecision(3) << opts.amplitude_applied << ",\n";
    }
    ss << "      \"segments_used\": " << segments_used << ",\n";
    ss << "      \"segments_rejected\": " << segments_rejected << ",\n";
    ss << "      \"overrides_applied\": " << (opts.apply_dsp_filters ? "true" : "false") << ",\n";
    if (opts.apply_dsp_filters) {
        ss << "      \"pass\": " << (eval_pass ? "true" : "false") << ",\n";
    }
    ss << "      \"peak_dbfs\": " << std::fixed << std::setprecision(1) << health.peak_dbfs << ",\n";
    ss << "      \"rms_dbfs\": " << std::fixed << std::setprecision(1) << health.rms_dbfs << ",\n";
    ss << "      \"clipped_samples\": " << health.clipped_samples << ",\n";
    ss << "      \"wav_file\": \"" << escape_json(opts.wav_file) << "\",\n";
    ss << "      \"spectrum\": {\n";
    ss << "        \"freqs_hz\": [";
    for (size_t k = 0; k < spectrum.freqs_hz.size(); ++k) {
        ss << std::fixed << std::setprecision(1) << spectrum.freqs_hz[k]
           << (k + 1 < spectrum.freqs_hz.size() ? ", " : "");
    }
    ss << "],\n        \"magnitudes_db\": [";
    for (size_t k = 0; k < spectrum.magnitudes_db.size(); ++k) {
        ss << std::fixed << std::setprecision(1) << spectrum.magnitudes_db[k]
           << (k + 1 < spectrum.magnitudes_db.size() ? ", " : "");
    }
    ss << "]\n      },\n      \"waveform\": {\n        \"min\": [";
    for (size_t k = 0; k < waveform.min_vals.size(); ++k) {
        ss << waveform.min_vals[k] << (k + 1 < waveform.min_vals.size() ? ", " : "");
    }
    ss << "],\n        \"max\": [";
    for (size_t k = 0; k < waveform.max_vals.size(); ++k) {
        ss << waveform.max_vals[k] << (k + 1 < waveform.max_vals.size() ? ", " : "");
    }
    ss << "]\n      }\n    }\n  ]\n}\n";
    return ss.str();
}

bool SessionRunner::analyze_wav_file(const std::string& wav_path,
                                     const WavAnalysisOptions& opts,
                                     std::string& out_json,
                                     std::string* error_out) {
    std::vector<int16_t> samples;
    uint32_t sample_rate = 0;
    if (!load_wav(wav_path, samples, sample_rate, error_out)) {
        return false;
    }

    WavAnalysisOptions local_opts = opts;
    if (local_opts.wav_file.empty()) {
        local_opts.wav_file = wav_path;
    }
    out_json = analyze_pcm_to_dev_json(samples, sample_rate, local_opts);
    return true;
}

ToneTestResult SessionRunner::run_tone_test(const ToneTestConfig& opts,
                                             const std::atomic<bool>* stop_flag) {
    ToneTestResult res;
    res.channel = (opts.channel == "right" || opts.channel == "both") ? opts.channel : "left";
    res.target_hz = std::clamp(opts.freq_hz, 50.0, 20000.0);
    res.f2_hz = (opts.f2_hz > 0.0) ? std::clamp(opts.f2_hz, 50.0, 20000.0) : 0.0;
    // Enforce >= 1.3s capture so steady-state FFT slices (skip + 48000 samples) never zero-pad.
    res.duration_s = std::clamp(opts.duration_s, 1.3, 10.0);
    res.amplitude_requested = opts.amplitude;
    // Enforce hard C++ acoustic safety ceiling
    res.amplitude_applied = std::clamp(opts.amplitude, 0.0, ToneTestConfig::kMaxSafeAmplitude);

    uint32_t fs = config_.audio.sample_rate;
    uint32_t total_samples = static_cast<uint32_t>(std::round(res.duration_s * static_cast<double>(fs)));
    if (total_samples < 1024) {
        total_samples = 1024;
    }

    double f_left = 0.0;
    double v_left = 0.0;
    double f_right = 0.0;
    double v_right = 0.0;
    if (res.channel == "left") {
        f_left = res.target_hz;
        v_left = res.amplitude_applied;
    } else if (res.channel == "right") {
        f_right = (res.f2_hz > 0.0) ? res.f2_hz : res.target_hz;
        v_right = res.amplitude_applied;
    } else {
        f_left = res.target_hz;
        v_left = res.amplitude_applied;
        f_right = (res.f2_hz > 0.0) ? res.f2_hz : res.target_hz;
        v_right = res.amplitude_applied;
    }

    auto tx_stereo = signal_gen::make_dual_tone(f_left, f_right, fs, total_samples, v_left, v_right);
    std::vector<int16_t> rx_mono(total_samples, 0);

    audio_engine_.run_duplex_fixed(tx_stereo, rx_mono);

    if (stop_flag && stop_flag->load()) {
        if (opts.json_stream) {
            std::cout << "{\"event\": \"aborted\", \"reason\": \"Tone test aborted\"}\n" << std::flush;
        }
        return res;
    }

    // Save captured WAV and sidecar Dev Inspector JSON
    std::string base_path;
    if (!opts.output_dir.empty()) {
        std::filesystem::create_directories(opts.output_dir);
        uint64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        base_path = opts.output_dir + "/tone-test-" + std::to_string(now_ms);
        res.wav_file = base_path + ".wav";
        save_wav(res.wav_file, rx_mono, fs);
    }

    auto health = dsp::compute_audio_health(rx_mono);
    res.rms_dbfs = health.rms_dbfs;
    res.peak_dbfs = health.peak_dbfs;
    res.clipped_samples = health.clipped_samples;

    // Estimate onset latency
    int16_t max_abs = 0;
    for (int16_t s : rx_mono) {
        int32_t a = std::abs(static_cast<int32_t>(s));
        if (a > max_abs) max_abs = static_cast<int16_t>(a);
    }
    if (max_abs > 10) {
        double thresh = std::max(10.0, 0.1 * static_cast<double>(max_abs));
        for (size_t i = 0; i < rx_mono.size(); ++i) {
            if (std::abs(static_cast<double>(rx_mono[i])) >= thresh) {
                res.latency_ms = static_cast<double>(i) * 1000.0 / static_cast<double>(fs);
                break;
            }
        }
    }

    WavAnalysisOptions analysis_opts;
    analysis_opts.target_hz = (res.channel == "right" && res.f2_hz > 0.0) ? res.f2_hz : res.target_hz;
    analysis_opts.f2_hz = (res.channel == "both") ? res.f2_hz : 0.0;
    analysis_opts.channel = res.channel;
    analysis_opts.latency_ms = res.latency_ms;
    analysis_opts.amplitude_applied = res.amplitude_applied;
    analysis_opts.wav_file = res.wav_file;

    double peak_hz = 0.0;
    double snr_db = 0.0;
    double thd_pct = 0.0;
    std::string sidecar_json = analyze_pcm_to_dev_json(
        rx_mono, fs, analysis_opts, &peak_hz, &snr_db, &thd_pct);
    res.measured_peak_hz = peak_hz;
    res.snr_db = snr_db;
    res.thd_percent = thd_pct;

    if (!base_path.empty()) {
        std::string dev_path = base_path + "-dev.json";
        std::ofstream dev_out(dev_path);
        if (dev_out.is_open()) {
            dev_out << sidecar_json;
            res.dev_telemetry_file = dev_path;
        }
    }

    if (opts.json_stream) {
        std::cout << res.to_json_line() << "\n" << std::flush;
    } else if (opts.verbose) {
        std::cout << "[TONE TEST] channel=" << res.channel
                  << " | target=" << res.target_hz << " Hz"
                  << " | peak=" << res.measured_peak_hz << " Hz"
                  << " | snr=" << res.snr_db << " dB"
                  << " | thd=" << res.thd_percent << "%"
                  << " | rms=" << res.rms_dbfs << " dBFS"
                  << " | peak=" << res.peak_dbfs << " dBFS"
                  << " | clipped=" << res.clipped_samples
                  << " | latency=" << res.latency_ms << " ms\n";
    }

    return res;
}

} // namespace session
} // namespace oae
