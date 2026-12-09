#include "oae/dsp_engine.hpp"
#include <cmath>
#include <complex>
#include <algorithm>
#include <numeric>
#include <iostream>

#ifdef OAE_USE_FFTW3
#include <fftw3.h>
#endif

namespace oae {
namespace dsp {

constexpr double EPSILON = 1e-12;

int32_t amp_check(std::span<const int16_t> samples) {
    int32_t max_avg = 0;
    int32_t counter = 0;
    int64_t sum_abs = 0;

    for (int16_t s : samples) {
        sum_abs += std::abs(static_cast<int32_t>(s));
        counter++;
        if (counter == 1000) {
            int32_t avg = static_cast<int32_t>(sum_abs / 1000);
            if (avg > max_avg) {
                max_avg = avg;
            }
            sum_abs = 0; // FIX: Reset accumulator for every 1000-sample block
            counter = 0;
        }
    }
    return max_avg;
}

double calc_art(const std::vector<double>& spec_power, uint32_t max_bin, uint32_t min_bin) {
    double sum = 0.0;
    uint32_t limit = std::min(max_bin, static_cast<uint32_t>(spec_power.size()));
    uint32_t start = std::min(min_bin, limit);
    for (uint32_t i = start; i < limit; ++i) {
        sum += 10.0 * std::log10(std::max(spec_power[i], EPSILON));
    }
    return (limit > start) ? (sum / static_cast<double>(limit - start)) : 0.0;
}

SnrResult calc_snr(const std::vector<double>& spec_power, uint32_t seglen, uint32_t track_tone_bin) {
    (void)seglen;
    size_t bin = track_tone_bin;
    size_t spec_size = spec_power.size();

    if (bin >= spec_size) {
        return {0.0, 0.0, 0.0};
    }

    size_t tol = 4;
    size_t fwindow = 200;

    // Hann window spreads a tone across 3 bins [bin - 1, bin + 1]; sum main-lobe power
    double signal_pwr = spec_power[bin];
    if (bin > 0) {
        signal_pwr += spec_power[bin - 1];
    }
    if (bin + 1 < spec_size) {
        signal_pwr += spec_power[bin + 1];
    }

    double noise_sum = 0.0;
    size_t noise_count = 0;

    // Left noise band: [bin - fwindow - tol, bin - tol] = [bin - 204, bin - 4]
    size_t left_start = (bin > fwindow + tol) ? (bin - fwindow - tol) : 0;
    size_t left_end = (bin > tol) ? (bin - tol) : 0;
    if (bin > tol) {
        for (size_t i = left_start; i <= left_end && i < spec_size; ++i) {
            noise_sum += spec_power[i];
            noise_count++;
        }
    }

    // Right noise band: [bin + tol, bin + tol + fwindow] = [bin + 4, bin + 204]
    size_t right_start = bin + tol;
    size_t right_end = std::min(bin + tol + fwindow, spec_size - 1);
    for (size_t i = right_start; i <= right_end; ++i) {
        noise_sum += spec_power[i];
        noise_count++;
    }

    double noise_pwr = (noise_count > 0) ? (noise_sum / static_cast<double>(noise_count)) : 1.0;

    double signal_db = 10.0 * std::log10(std::max(signal_pwr, EPSILON));
    double noise_db = 10.0 * std::log10(std::max(noise_pwr, EPSILON));
    double snr_db = signal_db - noise_db;

    return {signal_db, noise_db, snr_db};
}

// Built-in Bluestein / Cooley-Tukey Fallback FFT for zero-dependency builds
namespace fallback_fft {
    static void fft_radix2(std::vector<std::complex<double>>& a, bool invert) {
        size_t n = a.size();
        for (size_t i = 1, j = 0; i < n; i++) {
            size_t bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) std::swap(a[i], a[j]);
        }
        for (size_t len = 2; len <= n; len <<= 1) {
            double ang = 2.0 * M_PI / len * (invert ? -1 : 1);
            std::complex<double> wlen(std::cos(ang), std::sin(ang));
            for (size_t i = 0; i < n; i += len) {
                std::complex<double> w(1);
                for (size_t j = 0; j < len / 2; j++) {
                    std::complex<double> u = a[i + j];
                    std::complex<double> v = a[i + j + len / 2] * w;
                    a[i + j] = u + v;
                    a[i + j + len / 2] = u - v;
                    w *= wlen;
                }
            }
        }
        if (invert) {
            for (auto& x : a) x /= static_cast<double>(n);
        }
    }

    static size_t next_pow2(size_t n) {
        size_t p = 1;
        while (p < n) p <<= 1;
        return p;
    }

    // Bluestein's Chirp-Z algorithm: computes exact DFT for arbitrary size N in O(M log M)
    [[maybe_unused]] static std::vector<std::complex<double>> dft_bluestein(const std::vector<std::complex<double>>& x, bool invert) {
        size_t n = x.size();
        size_t m = next_pow2(2 * n - 1);

        std::vector<std::complex<double>> a(m, 0.0);
        std::vector<std::complex<double>> b(m, 0.0);

        double sgn = invert ? 1.0 : -1.0;
        std::vector<std::complex<double>> w(n);
        for (size_t i = 0; i < n; ++i) {
            double angle = sgn * M_PI * (static_cast<double>(i * i % (2 * n))) / static_cast<double>(n);
            w[i] = std::complex<double>(std::cos(angle), std::sin(angle));
            a[i] = x[i] * w[i];
            b[i] = std::conj(w[i]);
            if (i > 0) {
                b[m - i] = b[i];
            }
        }

        fft_radix2(a, false);
        fft_radix2(b, false);
        for (size_t i = 0; i < m; ++i) a[i] *= b[i];
        fft_radix2(a, true);

        std::vector<std::complex<double>> y(n);
        for (size_t i = 0; i < n; ++i) {
            y[i] = a[i] * w[i];
            if (invert) y[i] /= static_cast<double>(n);
        }
        return y;
    }
} // namespace fallback_fft

std::vector<double> compute_power_spectrum(const std::vector<double>& time_data) {
    size_t n = time_data.size();
    size_t half_n = n / 2 + 1;
    std::vector<double> power(half_n);

#ifdef OAE_USE_FFTW3
    double* in = fftw_alloc_real(n);
    fftw_complex* out = fftw_alloc_complex(half_n);
    fftw_plan plan = fftw_plan_dft_r2c_1d(static_cast<int>(n), in, out, FFTW_ESTIMATE);

    std::copy_n(time_data.data(), n, in);
    fftw_execute(plan);

    for (size_t i = 0; i < half_n; ++i) {
        double r = out[i][0];
        double c = out[i][1];
        power[i] = r * r + c * c;
    }

    fftw_destroy_plan(plan);
    fftw_free(in);
    fftw_free(out);
#else
    std::vector<std::complex<double>> cx(n);
    for (size_t i = 0; i < n; ++i) cx[i] = time_data[i];
    auto dft_res = fallback_fft::dft_bluestein(cx, false);
    for (size_t i = 0; i < half_n; ++i) {
        power[i] = std::norm(dft_res[i]);
    }
#endif

    return power;
}

std::vector<double> compute_hann_power_spectrum(const std::vector<double>& time_data) {
    if (time_data.empty()) {
        return {};
    }
    const size_t n = time_data.size();
    // RMS-normalized periodic Hann window: sqrt(N / sum(w^2)) = sqrt(8 / 3)
    // Preserves noise floor per-bin power and 3-bin main-lobe tone power while pushing sidelobes < -45 dB.
    constexpr double kHannRmsNorm = 1.632993161855452; // std::sqrt(8.0 / 3.0)
    std::vector<double> windowed(n);
    for (size_t i = 0; i < n; ++i) {
        double w = (n > 1)
            ? 0.5 * (1.0 - std::cos((2.0 * M_PI * static_cast<double>(i)) / static_cast<double>(n)))
            : 1.0;
        windowed[i] = time_data[i] * w * kHannRmsNorm;
    }
    return compute_power_spectrum(windowed);
}

std::vector<double> compute_magnitude_spectrum(const std::vector<double>& time_data) {
    auto pwr = compute_power_spectrum(time_data);
    std::vector<double> mag(pwr.size());
    for (size_t i = 0; i < pwr.size(); ++i) {
        mag[i] = std::sqrt(pwr[i]);
    }
    return mag;
}

std::vector<double> xcorr_fft(const std::vector<double>& preamble, const std::vector<double>& signal) {
    if (preamble.empty() || signal.empty()) {
        return {};
    }

    size_t sig_len = signal.size();
    // Zero-pad to power of 2 >= preamble.size() + signal.size() for true linear cross-correlation
    size_t n_fft = fallback_fft::next_pow2(preamble.size() + sig_len);

    std::vector<std::complex<double>> a_cx(n_fft, 0.0);
    std::vector<std::complex<double>> b_cx(n_fft, 0.0);

    double e_pre = 0.0;
    for (size_t i = 0; i < preamble.size(); ++i) {
        a_cx[i] = preamble[i];
        e_pre += preamble[i] * preamble[i];
    }
    double e_sig = 0.0;
    for (size_t i = 0; i < sig_len; ++i) {
        b_cx[i] = signal[i];
        e_sig += signal[i] * signal[i];
    }

    double denom = std::sqrt(e_pre * e_sig);
    if (denom <= EPSILON) {
        return std::vector<double>(sig_len, 0.0);
    }

    fallback_fft::fft_radix2(a_cx, false);
    fallback_fft::fft_radix2(b_cx, false);

    for (size_t i = 0; i < n_fft; ++i) {
        // Linear cross-correlation at positive lags: B * conj(A)
        b_cx[i] = b_cx[i] * std::conj(a_cx[i]);
    }

    fallback_fft::fft_radix2(b_cx, true);

    std::vector<double> corr(sig_len);
    for (size_t i = 0; i < sig_len; ++i) {
        corr[i] = b_cx[i].real() / denom;
    }
    return corr;
}

AudioHealthMetrics compute_audio_health(std::span<const int16_t> samples) {
    AudioHealthMetrics metrics;
    if (samples.empty()) {
        return metrics;
    }

    double max_abs = 0.0;
    double sum_sq = 0.0;
    uint32_t clipped = 0;

    for (int16_t s : samples) {
        double abs_val = std::abs(static_cast<double>(s));
        if (abs_val > max_abs) {
            max_abs = abs_val;
        }
        if (s >= 32767 || s <= -32767) {
            clipped++;
        }
        sum_sq += abs_val * abs_val;
    }

    double rms = std::sqrt(sum_sq / static_cast<double>(samples.size()));
    metrics.peak_dbfs = (max_abs > 0.0) ? std::max(-120.0, 20.0 * std::log10(max_abs / 32768.0)) : -120.0;
    metrics.rms_dbfs = (rms > 0.0) ? std::max(-120.0, 20.0 * std::log10(rms / 32768.0)) : -120.0;
    metrics.clipped_samples = clipped;
    return metrics;
}

WaveformEnvelope compute_waveform_envelope(std::span<const int16_t> samples, size_t target_points) {
    WaveformEnvelope env;
    if (samples.empty() || target_points == 0) {
        return env;
    }

    size_t buckets = std::min(target_points, samples.size());
    env.min_vals.reserve(buckets);
    env.max_vals.reserve(buckets);

    for (size_t b = 0; b < buckets; ++b) {
        size_t start = (b * samples.size()) / buckets;
        size_t end = ((b + 1) * samples.size()) / buckets;
        if (end <= start) end = start + 1;
        int16_t lo = samples[start];
        int16_t hi = samples[start];
        for (size_t i = start + 1; i < end && i < samples.size(); ++i) {
            if (samples[i] < lo) lo = samples[i];
            if (samples[i] > hi) hi = samples[i];
        }
        env.min_vals.push_back(lo);
        env.max_vals.push_back(hi);
    }
    return env;
}

DecimatedSpectrum decimate_spectrum_db(const std::vector<double>& spec_power,
                                       uint32_t sample_rate,
                                       double min_hz,
                                       double max_hz,
                                       size_t num_points) {
    DecimatedSpectrum out;
    if (spec_power.size() < 2 || num_points == 0 || sample_rate == 0) {
        return out;
    }

    double nyquist = static_cast<double>(sample_rate) / 2.0;
    double bin_hz = nyquist / static_cast<double>(spec_power.size() - 1);
    double clamped_min = std::max(0.0, min_hz);
    double clamped_max = std::min(nyquist, max_hz);
    if (clamped_max <= clamped_min) {
        return out;
    }

    out.freqs_hz.reserve(num_points);
    out.magnitudes_db.reserve(num_points);

    double step_hz = (clamped_max - clamped_min) / static_cast<double>(num_points);
    for (size_t p = 0; p < num_points; ++p) {
        double f_lo = clamped_min + static_cast<double>(p) * step_hz;
        double f_hi = f_lo + step_hz;
        double f_mid = 0.5 * (f_lo + f_hi);

        size_t idx_lo = static_cast<size_t>(std::floor(f_lo / bin_hz));
        size_t idx_hi = static_cast<size_t>(std::ceil(f_hi / bin_hz));
        idx_lo = std::min(idx_lo, spec_power.size() - 1);
        idx_hi = std::min(std::max(idx_lo, idx_hi), spec_power.size() - 1);

        double peak_pwr = 0.0;
        for (size_t idx = idx_lo; idx <= idx_hi; ++idx) {
            if (spec_power[idx] > peak_pwr) {
                peak_pwr = spec_power[idx];
            }
        }
        out.freqs_hz.push_back(f_mid);
        out.magnitudes_db.push_back(10.0 * std::log10(std::max(peak_pwr, EPSILON)));
    }
    return out;
}

namespace {

constexpr double kMinStartupTrimSeconds = 0.30; // Always drop >= 300 ms USB/ADC startup transient
constexpr double kMaxF1PhaseJumpRad = 0.20;    // ~11.5 deg; catches even 1-sample ALSA XRUN at >= 1640 Hz
constexpr double kMinF1PeakPcm = 10.0;
constexpr double kMinF1SnrDb = 10.0;
constexpr double kArtMinHz = 600.0;            // High-pass above hand tremor band
constexpr double kArtMaxHz = 6000.0;

bool has_clipped_sample(std::span<const int16_t> block) {
    for (int16_t s : block) {
        if (s >= 32767 || s <= -32767) {
            return true;
        }
    }
    return false;
}

double wrap_phase_pi(double delta) {
    while (delta > M_PI) delta -= 2.0 * M_PI;
    while (delta < -M_PI) delta += 2.0 * M_PI;
    return delta;
}

} // namespace

ToneDft compute_exact_tone_dft(std::span<const int16_t> block, uint32_t freq_hz, uint32_t sample_rate) {
    ToneDft out;
    if (block.empty() || freq_hz == 0 || sample_rate == 0) {
        return out;
    }
    const double omega = 2.0 * M_PI * static_cast<double>(freq_hz) / static_cast<double>(sample_rate);
    double re = 0.0;
    double im = 0.0;
    for (size_t j = 0; j < block.size(); ++j) {
        double angle = omega * static_cast<double>(j);
        double x = static_cast<double>(block[j]);
        re += x * std::cos(angle);
        im -= x * std::sin(angle);
    }
    double mag = std::hypot(re, im);
    out.peak_pcm = 2.0 * mag / static_cast<double>(block.size());
    out.phase_rad = std::atan2(im, re);
    return out;
}

CoherentAverageResult coherent_average_blocks(std::span<const int16_t> steady_samples,
                                              const CoherentAverageOptions& opts) {
    CoherentAverageResult out;
    uint32_t fs = opts.sample_rate;
    uint32_t seglen = opts.seglen;
    if (fs == 0 || seglen == 0 || steady_samples.size() < seglen) {
        return out;
    }

    uint32_t numsegs = static_cast<uint32_t>(steady_samples.size() / seglen);
    std::vector<double> sumbuffer(seglen, 0.0);
    std::vector<double> avbuffer(seglen, 0.0);
    std::vector<double> last_block_spec;
    std::vector<double> block_double(seglen, 0.0);

    bool has_clean_baseline = false;
    double baseline_art = 0.0;
    bool ref_has_f1 = false;
    double ref_f1_phase = 0.0;
    uint32_t ref_block_idx = 0;

    uint32_t min_art_bin = static_cast<uint32_t>(
        std::round(kArtMinHz * static_cast<double>(seglen) / static_cast<double>(fs)));
    uint32_t max_art_bin = static_cast<uint32_t>(
        std::round(kArtMaxHz * static_cast<double>(seglen) / static_cast<double>(fs)));

    for (uint32_t i = 0; i < numsegs; ++i) {
        std::span<const int16_t> block = steady_samples.subspan(static_cast<size_t>(i) * seglen, seglen);
        for (uint32_t j = 0; j < seglen; ++j) {
            block_double[j] = static_cast<double>(block[j]);
        }

        last_block_spec = compute_hann_power_spectrum(block_double);
        double block_art = opts.enable_artifact_filter
                               ? calc_art(last_block_spec, max_art_bin, min_art_bin)
                               : 0.0;

        ToneDft block_f1_dft;
        bool block_has_f1 = false;
        if (opts.enable_phase_lock && opts.lock_freq_hz > 0) {
            block_f1_dft = compute_exact_tone_dft(block, opts.lock_freq_hz, fs);
            uint32_t f1_bin = static_cast<uint32_t>(
                std::round(static_cast<double>(opts.lock_freq_hz) * static_cast<double>(seglen) / static_cast<double>(fs)));
            SnrResult f1_snr = calc_snr(last_block_spec, seglen, f1_bin);
            block_has_f1 = (block_f1_dft.peak_pcm >= kMinF1PeakPcm && f1_snr.snr_db >= kMinF1SnrDb);
        }

        bool ignore = false;
        if (opts.enable_artifact_filter) {
            if (has_clipped_sample(block) || amp_check(block) > opts.amp_threshold) {
                ignore = true;
            } else if (has_clean_baseline && (block_art - baseline_art >= opts.art_threshold_db)) {
                ignore = true;
            }
        }

        if (!ignore && has_clean_baseline && opts.enable_phase_lock && ref_has_f1 && block_has_f1) {
            double delta_sec = static_cast<double>(i - ref_block_idx) *
                               (static_cast<double>(seglen) / static_cast<double>(fs));
            double expected_phase = ref_f1_phase + 2.0 * M_PI * static_cast<double>(opts.lock_freq_hz) * delta_sec;
            double phase_diff = wrap_phase_pi(block_f1_dft.phase_rad - expected_phase);
            if (std::abs(phase_diff) > kMaxF1PhaseJumpRad) {
                ignore = true;
            }
        }

        if (ignore) {
            out.segments_rejected++;
            continue;
        }

        if (!has_clean_baseline) {
            has_clean_baseline = true;
            baseline_art = block_art;
            ref_has_f1 = block_has_f1;
            ref_f1_phase = block_f1_dft.phase_rad;
            ref_block_idx = i;
        }

        for (uint32_t j = 0; j < seglen; ++j) {
            sumbuffer[j] += block_double[j];
        }
        out.segments_used++;

        if (opts.target_clean_blocks > 0 && out.segments_used >= opts.target_clean_blocks) {
            break;
        }
    }

    if (out.segments_used == 0) {
        out.spec_power = std::move(last_block_spec);
    } else {
        for (uint32_t j = 0; j < seglen; ++j) {
            avbuffer[j] = sumbuffer[j] / static_cast<double>(out.segments_used);
        }
        out.spec_power = compute_hann_power_spectrum(avbuffer);
    }
    return out;
}

DpoaeResult process_frequency_pair(std::span<const int16_t> raw_recording,
                                   const FrequencyPair& pair,
                                   const OaeConfig& config,
                                   std::vector<double>* out_spec_power) {
    uint32_t fs = config.audio.sample_rate;
    uint32_t seglen = config.audio.process_window_length(); // 48000
    uint32_t trim_len = config.audio.init_trim_length();

    DpoaeResult result;
    result.f2 = pair.f2;
    result.f1 = pair.f1;
    result.oae_bin = pair.oae_bin;
    result.imd_bin = pair.imd_bin;

    if (fs == 0 || seglen == 0) {
        return result;
    }

    // Unconditionally discard the first 300 ms on real captures so USB/ADC transients never enter block 0,
    // while keeping short (< min_trim + 1s) standalone bench WAV evaluations intact.
    uint32_t min_startup_trim = static_cast<uint32_t>(std::round(kMinStartupTrimSeconds * static_cast<double>(fs)));
    if (raw_recording.size() >= static_cast<size_t>(min_startup_trim) + seglen) {
        trim_len = std::max(trim_len, min_startup_trim);
    }

    if (raw_recording.size() <= static_cast<size_t>(trim_len) + seglen - 1) {
        return result;
    }

    CoherentAverageOptions avg_opts;
    avg_opts.sample_rate = fs;
    avg_opts.seglen = seglen;
    avg_opts.lock_freq_hz = pair.f1;
    avg_opts.target_clean_blocks = config.test.target_clean_blocks;
    avg_opts.enable_artifact_filter = config.artifact.enabled;
    avg_opts.enable_phase_lock = config.artifact.enabled;
    avg_opts.amp_threshold = config.artifact.amp_threshold;
    avg_opts.art_threshold_db = config.artifact.art_threshold_db;

    CoherentAverageResult avg = coherent_average_blocks(raw_recording.subspan(trim_len), avg_opts);
    uint32_t segcounter = avg.segments_used;
    uint32_t rejected_count = avg.segments_rejected;
    std::vector<double> spec_power = std::move(avg.spec_power);

    bool all_rejected = (segcounter == 0);
    if (spec_power.empty()) {
        return result;
    }

    // Final evaluation on the coherently averaged spectrum (or last raw block if all were rejected)
    SnrResult calc_oae = calc_snr(spec_power, seglen, pair.oae_bin);
    SnrResult calc_imd = calc_snr(spec_power, seglen, pair.imd_bin);

    // Ambient noise in [0, 1000 Hz)
    double ambient_sum = 0.0;
    for (size_t i = 0; i < 1000 && i < spec_power.size(); ++i) {
        ambient_sum += 10.0 * std::log10(std::max(spec_power[i], EPSILON));
    }
    result.ambient_noise_db = ambient_sum / 1000.0;

    double snr1 = calc_oae.signal_db - calc_oae.noise_db;
    double snr2 = calc_imd.signal_db - calc_imd.noise_db;

    double sig = 0.0;
    double noise = 0.0;

    if (snr2 > config.artifact.imd_threshold) {
        sig = snr1;
        noise = snr2;
    } else {
        sig = calc_oae.signal_db;
        noise = calc_oae.noise_db;
    }

    // Compare unrounded floating-point SNR directly against snr_threshold_db (no std::ceil).
    double final_snr = sig - noise;

    // Map coherent OAE peak to dBFS (independent of FFT length), and to dB SPL when mic calibration is set.
    double oae_dbfs = calc_oae.signal_db - 20.0 * std::log10(0.5 * static_cast<double>(seglen) * 32768.0);
    const auto& profile = config.active_profile();
    bool spl_ok = true;
    if (profile.mic_spl_offset_db.has_value()) {
        result.has_spl_calibration = true;
        result.oae_spl_db = oae_dbfs + *profile.mic_spl_offset_db;
        spl_ok = (result.oae_spl_db >= config.test.spl_threshold_db);
    } else {
        result.has_spl_calibration = false;
        result.oae_spl_db = oae_dbfs;
    }

    result.signal_db = sig;
    result.noise_db = noise;
    result.snr_db = final_snr;
    result.segments_used = segcounter;
    result.segments_rejected = rejected_count;
    result.pass = (!all_rejected && final_snr >= config.test.snr_threshold_db && spl_ok);

    if (out_spec_power != nullptr) {
        *out_spec_power = spec_power;
    }

    return result;
}

} // namespace dsp
} // namespace oae
