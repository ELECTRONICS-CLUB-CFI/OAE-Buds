#include "oae/calibrator.hpp"
#include "oae/signal_gen.hpp"
#include "oae/dsp_engine.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <iostream>

namespace oae {
namespace calib {

constexpr double EPSILON = 1e-12;
constexpr double kMinChirpLatencyMs = 5.0;
constexpr double kMaxChirpLatencyMs = 300.0;
constexpr double kMinChirpPeakToRms = 5.0;

FitChecker::FitChecker(const FitCheckConfig& config, uint32_t sample_rate)
    : config_(config), sample_rate_(sample_rate) {
    double attack_time = 0.01;  // 10ms responsive attack
    double release_time = 0.05; // 50ms release
    gain_attack_ = std::exp(-1.0 / (sample_rate_ * attack_time));
    gain_release_ = std::exp(-1.0 / (sample_rate_ * release_time));
}

void FitChecker::reset() {
    env_out_ = 0.0;
    first_buffer_ = true;
    env_history_.clear();
    last_envelope_ = 0.0;
    consecutive_passes_ = 0;
    sealed_ = false;
}

double FitChecker::compute_envelope(std::span<const int16_t> buffer) {
    if (buffer.empty()) return 0.0;
    if (first_buffer_) {
        env_out_ = std::abs(static_cast<double>(buffer[0]));
        first_buffer_ = false;
    }
    double accum = 0.0;
    for (int16_t s : buffer) {
        double env_in = std::abs(static_cast<double>(s));
        if (env_out_ < env_in) {
            env_out_ = env_in + gain_attack_ * (env_out_ - env_in);
        } else {
            env_out_ = env_in + gain_release_ * (env_out_ - env_in);
        }
        accum += env_out_;
    }
    return accum / static_cast<double>(buffer.size());
}

bool FitChecker::process_buffer(std::span<const int16_t> buffer) {
    double env = compute_envelope(buffer);
    last_envelope_ = env;
    int32_t env_val = static_cast<int32_t>(env);

    if (env_val >= config_.seal_check_threshold && env_val <= config_.seal_occlusion_threshold) {
        consecutive_passes_++;
    } else {
        consecutive_passes_ = 0;
    }

    if (consecutive_passes_ >= config_.consecutive_pass_buffers) {
        sealed_ = true;
    } else {
        sealed_ = false;
    }

    return sealed_;
}

std::pair<double, double> Calibrator::compute_tone_spl_and_gain(
    uint32_t freq,
    const std::vector<double>& segment,
    size_t tone_index,
    const CalibrationPolynomials& calib,
    uint32_t sample_rate) {

    double default_gain = (tone_index < calib.defaults.size()) ? calib.defaults[tone_index] : 0.15;
    if (segment.empty() || sample_rate == 0) {
        return {default_gain, -120.0};
    }

    // Exact Hann-windowed DFT dot product at `freq` Hz (eliminates 10 Hz bin quantization & sinc nulls),
    // normalized by Hann coherent gain so amplitude matches unwindowed on-bin calibration polynomials.
    const size_t n = segment.size();
    const double n_dbl = static_cast<double>(n);
    const double omega = 2.0 * M_PI * static_cast<double>(freq) / static_cast<double>(sample_rate);
    double re = 0.0;
    double im = 0.0;
    double w_sum = 0.0;

    for (size_t i = 0; i < n; ++i) {
        double w = (n > 1)
                       ? 0.5 * (1.0 - std::cos((2.0 * M_PI * static_cast<double>(i)) / static_cast<double>(n - 1)))
                       : 1.0;
        double x = segment[i] * w;
        double angle = omega * static_cast<double>(i);
        re += x * std::cos(angle);
        im -= x * std::sin(angle);
        w_sum += w;
    }

    double cg_scale = (w_sum > EPSILON) ? (n_dbl / w_sum) : 1.0;
    double peak = cg_scale * std::hypot(re, im);
    double amp_db = 20.0 * std::log10(std::max(peak, EPSILON));

    double p1 = (tone_index < calib.p1.size()) ? calib.p1[tone_index] : 1.0;
    double p2 = (tone_index < calib.p2.size()) ? calib.p2[tone_index] : -50.0;
    double a = (tone_index < calib.a.size()) ? calib.a[tone_index] : 1e-7;
    double b = (tone_index < calib.b.size()) ? calib.b[tone_index] : 0.115;
    double spl_target = (tone_index < calib.spl_targets.size()) ? calib.spl_targets[tone_index] : 60.0;
    double max_gain = (tone_index < calib.maxvals.size()) ? calib.maxvals[tone_index] : 0.50;

    double spl = p1 * amp_db + p2;
    double delta = spl_target - spl;
    double target_rx = amp_db + delta;
    double target_tx = a * std::exp(b * target_rx);

    if (target_tx > max_gain || target_tx < 0.001) {
        target_tx = default_gain;
    }

    return {target_tx, amp_db};
}

CalibResult Calibrator::calibrate(std::span<const int16_t> recording,
                                  const OaeConfig& config,
                                  DeviceProfile& profile) {
    CalibResult res;
    uint32_t fs = config.audio.sample_rate;
    if (recording.empty() || fs == 0) {
        return res;
    }

    // Generate local chirp reference to cross-correlate against
    auto ref_chirp = signal_gen::make_linear_chirp(
        config.vol_calib.chirp_start_hz,
        config.vol_calib.chirp_end_hz,
        config.vol_calib.chirp_duration_seconds,
        fs, 0.0, 0.5);

    // Search window: first 0.5 s of recording (24,000 samples)
    size_t search_len = std::min(recording.size(), static_cast<size_t>(config.vol_calib.latency_search_window_seconds * fs));
    if (ref_chirp.empty() || search_len < ref_chirp.size()) {
        return res;
    }

    std::vector<double> pre(ref_chirp.begin(), ref_chirp.end());
    std::vector<double> s1(recording.begin(), recording.begin() + search_len);

    // Linear energy-normalized cross-correlation (xcorr_fft zero-pads >= pre.size() + s1.size())
    auto corr = dsp::xcorr_fft(pre, s1);
    if (corr.empty()) {
        return res;
    }

    size_t max_idx = 0;
    double max_val = 0.0;
    double sum_sq = 0.0;
    for (size_t i = 0; i < corr.size(); ++i) {
        sum_sq += corr[i] * corr[i];
        if (corr[i] > max_val) {
            max_val = corr[i];
            max_idx = i;
        }
    }

    double rms_corr = std::sqrt(sum_sq / static_cast<double>(corr.size()));
    double peak_to_rms = (rms_corr > EPSILON) ? (max_val / rms_corr) : 0.0;

    res.chirp_onset_sample = static_cast<int32_t>(max_idx);
    res.chirp_latency_ms = (static_cast<double>(max_idx) / static_cast<double>(fs)) * 1000.0;
    res.chirp_peak_to_rms = peak_to_rms;

    if (max_val <= 0.0 ||
        res.chirp_latency_ms < kMinChirpLatencyMs ||
        res.chirp_latency_ms > kMaxChirpLatencyMs ||
        peak_to_rms < kMinChirpPeakToRms) {
        return res;
    }

    size_t idx = max_idx + pre.size();
    auto active_pairs = config.get_active_pairs();
    size_t num_pairs = std::min(active_pairs.size(), size_t(4));

    size_t pad_samples = static_cast<size_t>(config.vol_calib.pad_duration_seconds * fs);
    size_t examine_samples = static_cast<size_t>(config.vol_calib.examine_duration_seconds * fs);
    size_t tone_samples = static_cast<size_t>(config.vol_calib.tone_duration_seconds * fs);

    size_t tone_counter = 0;
    for (size_t i = 0; i < num_pairs; ++i) {
        size_t ss1 = idx + pad_samples;
        size_t ee1 = ss1 + examine_samples;
        size_t ss2 = ss1 + tone_samples;
        size_t ee2 = ss2 + examine_samples;

        if (ee2 >= recording.size()) {
            break;
        }

        std::vector<double> seg1(recording.begin() + ss1, recording.begin() + ee1);
        std::vector<double> seg2(recording.begin() + ss2, recording.begin() + ee2);

        uint32_t f1 = active_pairs[i].f1;
        uint32_t f2 = active_pairs[i].f2;

        auto [v1, amp1] = compute_tone_spl_and_gain(f1, seg1, tone_counter, profile.calibration, fs);
        auto [v2, amp2] = compute_tone_spl_and_gain(f2, seg2, tone_counter + 1, profile.calibration, fs);

        res.calibrated_vol3[f1] = v1;
        res.calibrated_vol3[f2] = v2;

        res.measured_amplitudes_db.push_back(amp1);
        res.measured_amplitudes_db.push_back(amp2);

        idx += tone_samples * 2;
        tone_counter += 2;
    }

    res.success = (tone_counter == 8);
    if (res.success) {
        for (const auto& [freq_key, gain_val] : res.calibrated_vol3) {
            profile.vol3[freq_key] = gain_val;
        }
    }
    return res;
}

} // namespace calib
} // namespace oae
