#pragma once

#include <vector>
#include <span>
#include <cstdint>
#include <utility>
#include "oae_config.hpp"

namespace oae {
namespace dsp {

struct SnrResult {
    double signal_db = 0.0;
    double noise_db = 0.0;
    double snr_db = 0.0;
};

struct DpoaeResult {
    uint32_t f2 = 0;
    uint32_t f1 = 0;
    uint32_t oae_bin = 0;
    uint32_t imd_bin = 0;

    double signal_db = 0.0;
    double noise_db = 0.0;
    double snr_db = 0.0;
    double oae_spl_db = 0.0;
    double ambient_noise_db = 0.0;

    bool pass = false;
    bool has_spl_calibration = false;
    uint32_t segments_used = 0;
    uint32_t segments_rejected = 0;
};

// Amplitude check matching Signal.ampCheck() with BUG FIX:
// Accurately resets summer=0 every 1000 samples and sums absolute values
int32_t amp_check(std::span<const int16_t> samples);

// Compute high-passed broadband artifact metric:
// Mean 10*log10(power) over bins [min_bin, max_bin) (default 600..6000 Hz)
double calc_art(const std::vector<double>& spec_power, uint32_t max_bin = 6000, uint32_t min_bin = 600);

// Calculate SNR matching Signal.calcSNR():
// Sums [bin - 1, bin + 1] for Hann main-lobe signal power vs +/-200 Hz sidebands starting at +/-4 bins
SnrResult calc_snr(const std::vector<double>& spec_power, uint32_t seglen, uint32_t track_tone_bin);

struct AudioHealthMetrics {
    double peak_dbfs = -120.0;
    double rms_dbfs = -120.0;
    uint32_t clipped_samples = 0;
};

struct WaveformEnvelope {
    std::vector<int16_t> min_vals;
    std::vector<int16_t> max_vals;
};

struct DecimatedSpectrum {
    std::vector<double> freqs_hz;
    std::vector<double> magnitudes_db;
};

// Compute peak dBFS, RMS dBFS, and clipped sample count (|s| >= 32767)
AudioHealthMetrics compute_audio_health(std::span<const int16_t> samples);

// Downsample time-domain signal into min/max envelope buckets for UI plotting
WaveformEnvelope compute_waveform_envelope(std::span<const int16_t> samples, size_t target_points = 500);

// Peak-hold decimation of power spectrum into dB magnitudes across [min_hz, max_hz]
DecimatedSpectrum decimate_spectrum_db(const std::vector<double>& spec_power,
                                       uint32_t sample_rate,
                                       double min_hz = 500.0,
                                       double max_hz = 6000.0,
                                       size_t num_points = 512);

struct ToneDft {
    double peak_pcm = 0.0;
    double phase_rad = 0.0;
};

struct CoherentAverageOptions {
    uint32_t sample_rate = 48000;
    uint32_t seglen = 48000;
    uint32_t lock_freq_hz = 0;         // Primary frequency for XRUN phase-lock check (0 disables)
    uint32_t target_clean_blocks = 0;  // 0 = average all available clean blocks
    bool enable_artifact_filter = false;
    bool enable_phase_lock = true;
    int32_t amp_threshold = 11700;
    double art_threshold_db = 4.0;
};

struct CoherentAverageResult {
    std::vector<double> spec_power;
    uint32_t segments_used = 0;
    uint32_t segments_rejected = 0;
};

// Exact unwindowed single-frequency DFT at freq_hz for phase tracking
ToneDft compute_exact_tone_dft(std::span<const int16_t> block, uint32_t freq_hz, uint32_t sample_rate);

// Coherently average steady-state seglen blocks with optional artifact filtering & f1 XRUN phase-lock guard
CoherentAverageResult coherent_average_blocks(std::span<const int16_t> steady_samples,
                                              const CoherentAverageOptions& opts);

// Coherent averaging, artifact rejection, power spectrum, and DPOAE SNR evaluation
// Implements the complete Signal.work() pipeline from Android Java
DpoaeResult process_frequency_pair(std::span<const int16_t> raw_recording,
                                   const FrequencyPair& pair,
                                   const OaeConfig& config,
                                   std::vector<double>* out_spec_power = nullptr);

// Real-to-complex FFT returning squared magnitude (power spectrum) of length N/2 + 1
std::vector<double> compute_power_spectrum(const std::vector<double>& time_data);

// Real-to-complex FFT multiplied by RMS-normalized periodic Hann window (length N/2 + 1)
std::vector<double> compute_hann_power_spectrum(const std::vector<double>& time_data);

// Linear magnitude spectrum for calibration
std::vector<double> compute_magnitude_spectrum(const std::vector<double>& time_data);

// Cross-correlation of preamble and signal via FFT/IFFT:
// Returns real cross-correlation array of length sig_len
std::vector<double> xcorr_fft(const std::vector<double>& preamble,
                              const std::vector<double>& signal);

} // namespace dsp
} // namespace oae
