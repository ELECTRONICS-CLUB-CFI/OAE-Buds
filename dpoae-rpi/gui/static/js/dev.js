/**
 * Developer / Lab Tab Controller:
 *  - Lazy Visible-Only Chart.js Initialization & In-Place chart.update("none")
 *  - Decimated Waveform & Pre-Formatted {x, y} Spectrum Rendering
 *  - Media Decoder Leak Prevention for <audio controls>
 *  - Incremental DocumentFragment + rAF Batched Live Telemetry Console
 */

import { store, notify, updateSettings, getEffectiveTheme, clearDevLogs } from "./store.js";
import { escapeHtml } from "./dpgram_chart.js";

function isDevPanelVisible() {
  if (!store.settings.dev_mode || store.activeTab !== "dev") return false;
  const panel = document.getElementById("panel-dev");
  return Boolean(panel && !panel.classList.contains("hidden"));
}

function getClippedDpr() {
  return Math.min(typeof window !== "undefined" ? window.devicePixelRatio || 1 : 1, 1.5);
}

let localAudioObjectUrl = null;

function revokeLocalAudioUrl() {
  if (localAudioObjectUrl) {
    try {
      URL.revokeObjectURL(localAudioObjectUrl);
    } catch (_) {
      // ignore in non-browser test environments
    }
    localAudioObjectUrl = null;
  }
}

function releaseAudioElement(audioEl) {
  if (!audioEl) return;
  try {
    audioEl.pause();
    if (audioEl.hasAttribute("src")) {
      audioEl.removeAttribute("src");
      audioEl.load();
    }
  } catch (_) {
    // ignore media reset errors in headless/non-DOM envs
  }
}

function destroyDevCanvasChart(canvasId) {
  const el = document.getElementById(canvasId);
  if (el && el._oaeChart) {
    el._oaeChart.destroy();
    el._oaeChart = null;
    el._oaeChartMode = null;
  }
}

const markerOverlayPlugin = {
  id: "oaeDevMarkers",
  afterDatasetsDraw(chart, _args, pluginOptions) {
    const markers = pluginOptions?.markers || [];
    const noiseDb = pluginOptions?.noiseDb;
    const xScale = chart.scales.x;
    const yScale = chart.scales.y;
    if (!xScale || !yScale) return;

    const ctx = chart.ctx;
    ctx.save();

    if (typeof noiseDb === "number" && Number.isFinite(noiseDb)) {
      const yPos = yScale.getPixelForValue(noiseDb);
      if (yPos >= yScale.top && yPos <= yScale.bottom) {
        ctx.beginPath();
        ctx.setLineDash([5, 4]);
        ctx.strokeStyle = pluginOptions.noiseLineColor || "#64748b";
        ctx.lineWidth = 1.5;
        ctx.moveTo(xScale.left, yPos);
        ctx.lineTo(xScale.right, yPos);
        ctx.stroke();
      }
    }

    for (const m of markers) {
      if (!m || typeof m.hz !== "number" || m.hz < xScale.min || m.hz > xScale.max) continue;
      const xPos = xScale.getPixelForValue(m.hz);
      ctx.beginPath();
      ctx.setLineDash([4, 3]);
      ctx.strokeStyle = m.color;
      ctx.lineWidth = 2;
      ctx.moveTo(xPos, yScale.top);
      ctx.lineTo(xPos, yScale.bottom);
      ctx.stroke();
    }
    ctx.restore();
  },
};

const barValueLabelPlugin = {
  id: "oaeBarLabels",
  afterDatasetsDraw(chart, _args, pluginOptions) {
    const meta = chart.getDatasetMeta(0);
    if (!meta || !meta.data) return;
    const values = chart.data.datasets?.[0]?.data || [];
    const ctx = chart.ctx;
    ctx.save();
    ctx.fillStyle = pluginOptions?.textColor || "#cbd5e1";
    ctx.font = "700 11px sans-serif";
    ctx.textAlign = "center";
    meta.data.forEach((bar, i) => {
      const val = Number(values[i]);
      if (!Number.isFinite(val)) return;
      if (val >= 0) {
        ctx.textBaseline = "bottom";
        const yPos = Math.max(chart.chartArea.top + 14, bar.y - 4);
        ctx.fillText(`${val.toFixed(1)} dB`, bar.x, yPos);
      } else {
        ctx.textBaseline = "top";
        const yPos = Math.min(chart.chartArea.bottom - 14, bar.y + 4);
        ctx.fillText(`${val.toFixed(1)} dB`, bar.x, yPos);
      }
    });
    ctx.restore();
  },
};

function decimateEnvelopePoints(mins, maxs, targetPoints = 400) {
  const n = Math.min(Array.isArray(mins) ? mins.length : 0, Array.isArray(maxs) ? maxs.length : 0);
  if (n === 0) return { minPts: [], maxPts: [] };
  if (n <= targetPoints) {
    const minPts = new Array(n);
    const maxPts = new Array(n);
    for (let i = 0; i < n; i += 1) {
      minPts[i] = { x: i, y: Number(mins[i]) };
      maxPts[i] = { x: i, y: Number(maxs[i]) };
    }
    return { minPts, maxPts };
  }

  const bucketSize = n / targetPoints;
  const minPts = new Array(targetPoints);
  const maxPts = new Array(targetPoints);
  for (let b = 0; b < targetPoints; b += 1) {
    const start = Math.floor(b * bucketSize);
    const end = Math.min(n, Math.max(start + 1, Math.floor((b + 1) * bucketSize)));
    let lo = Infinity;
    let hi = -Infinity;
    for (let j = start; j < end; j += 1) {
      const vLo = Number(mins[j]);
      const vHi = Number(maxs[j]);
      if (vLo < lo) lo = vLo;
      if (vHi > hi) hi = vHi;
    }
    minPts[b] = { x: b, y: lo };
    maxPts[b] = { x: b, y: hi };
  }
  return { minPts, maxPts };
}

let latestKnownRunFilename = null;
let activeSpectrumRequestId = 0;

export async function fetchDevWavs() {
  if (!store.settings.dev_mode) return;
  try {
    const resp = await fetch("/api/dev/wavs?limit=50", { cache: "no-store" });
    if (!resp.ok) return;
    const data = await resp.json();
    store.dev.wavs = data.wavs || [];
  } catch (err) {
    console.error("Failed to fetch dev wavs:", err);
  }
}

export async function fetchDevRuns(options = {}) {
  if (!store.settings.dev_mode) return;
  const opts = options && typeof options === "object" && !("target" in options) ? options : {};
  const selectLatest = Boolean(opts.selectLatest);
  const preferredFilename = typeof opts.preferredFilename === "string" && opts.preferredFilename ? opts.preferredFilename : null;

  try {
    const [runsResp] = await Promise.all([
      fetch("/api/dev/runs?limit=30", { cache: "no-store" }),
      fetchDevWavs(),
    ]);
    if (!runsResp.ok) return;
    const data = await runsResp.json();
    const prevNewest = latestKnownRunFilename;
    const runs = data.runs || [];
    store.dev.runs = runs;
    const newest = runs.length > 0 ? runs[0].filename : null;
    latestKnownRunFilename = newest;

    if (!runs.length) {
      if (!String(store.dev.selectedRunFilename || "").startsWith("upload:") && !String(store.dev.selectedRunFilename || "").startsWith("wav:")) {
        store.dev.selectedRunFilename = null;
        store.dev.spectrumData = null;
        store.dev.selectedPairIndex = 0;
      }
      notify("dev_metrics");
      return;
    }

    const isEphemeralWav =
      String(store.dev.selectedRunFilename || "").startsWith("upload:") ||
      String(store.dev.selectedRunFilename || "").startsWith("wav:");
    const selectedStillExists =
      Boolean(store.dev.selectedRunFilename) &&
      runs.some((r) => r.filename === store.dev.selectedRunFilename);

    let targetFilename = store.dev.selectedRunFilename;
    if (preferredFilename && runs.some((r) => r.filename === preferredFilename)) {
      targetFilename = preferredFilename;
    } else if (selectLatest) {
      targetFilename = newest;
    } else if (isEphemeralWav && !preferredFilename) {
      notify("dev_metrics");
      return;
    } else if (!selectedStillExists) {
      targetFilename = newest;
    } else if (prevNewest && newest && newest !== prevNewest) {
      // A newer recording appeared on disk since last fetch: switch to it automatically
      targetFilename = newest;
    }

    if (targetFilename && (targetFilename !== store.dev.selectedRunFilename || !store.dev.spectrumData)) {
      await loadDevSpectrum(targetFilename);
      return;
    }
  } catch (err) {
    console.error("Failed to fetch dev runs:", err);
  }
  notify("dev_metrics");
}

let lastUploadedWavFile = null;
let analysisNonce = 0;

export async function loadDevSpectrum(filename) {
  if (!filename) return;
  const reqId = ++activeSpectrumRequestId;
  store.dev.selectedRunFilename = filename;
  store.dev.wavAnalyzeError = null;
  lastUploadedWavFile = null;
  revokeLocalAudioUrl();
  try {
    const resp = await fetch(`/api/dev/spectrum/${encodeURIComponent(filename)}`, { cache: "no-store" });
    if (reqId !== activeSpectrumRequestId) return;
    if (resp.ok) {
      store.dev.spectrumData = await resp.json();
      store.dev.selectedPairIndex = 0;
      analysisNonce += 1;
    }
  } catch (err) {
    console.error("Failed to load dev spectrum:", err);
  }
  if (reqId === activeSpectrumRequestId) {
    notify("dev_metrics");
  }
}

function readOptionalWavFreq(id) {
  const el = document.getElementById(id);
  const raw = el ? el.value.trim() : "";
  if (!raw) return null;
  const n = Number(raw);
  return Number.isFinite(n) && n >= 50 && n <= 20000 ? n : null;
}

function appendWavOverrideQuery(qs) {
  if (!store.settings.dev_overrides_enabled) return;
  const ov = store.settings.dev_overrides || {};
  const cfg = store.config || {};
  const amp = ov.amp_threshold ?? cfg.amp_threshold;
  const art = ov.art_threshold_db ?? cfg.art_threshold_db;
  const snr = ov.snr_threshold_db ?? cfg.snr_threshold_db;
  qs.set("use_overrides", "true");
  if (Number.isFinite(Number(amp)) && Number(amp) >= 1) qs.set("amp_threshold", String(Math.round(Number(amp))));
  if (Number.isFinite(Number(art)) && Number(art) >= 0.5) qs.set("art_threshold_db", String(Number(art)));
  if (Number.isFinite(Number(snr))) qs.set("snr_threshold_db", String(Number(snr)));
}

function reanalyzeCurrentWavIfActive() {
  const sel = String(store.dev.selectedRunFilename || "");
  if (sel.startsWith("upload:") && lastUploadedWavFile) {
    analyzeUploadedWav(lastUploadedWavFile, readOptionalWavFreq("dev-wav-target-hz"), readOptionalWavFreq("dev-wav-f2-hz"));
  } else if (sel.startsWith("wav:")) {
    analyzeSavedWav(sel.slice(4), readOptionalWavFreq("dev-wav-target-hz"), readOptionalWavFreq("dev-wav-f2-hz"));
  }
}

export async function analyzeSavedWav(filename, targetHz = null, f2Hz = null) {
  if (!filename) return;
  const reqId = ++activeSpectrumRequestId;
  store.dev.wavAnalyzeBusy = true;
  store.dev.wavAnalyzeError = null;
  lastUploadedWavFile = null;
  notify("dev_metrics");

  const qs = new URLSearchParams();
  if (targetHz !== null && targetHz > 0) qs.set("target_hz", String(targetHz));
  if (f2Hz !== null && f2Hz > 0) qs.set("f2_hz", String(f2Hz));
  appendWavOverrideQuery(qs);
  const query = qs.toString() ? `?${qs.toString()}` : "";

  try {
    const resp = await fetch(`/api/dev/analyze-wav/${encodeURIComponent(filename)}${query}`, {
      cache: "no-store",
    });
    const body = await resp.json().catch(() => ({}));
    if (reqId !== activeSpectrumRequestId) return;
    if (!resp.ok) {
      throw new Error(body.detail || `Failed to analyze WAV (HTTP ${resp.status})`);
    }
    revokeLocalAudioUrl();
    store.dev.selectedRunFilename = body.filename || `wav:${filename}`;
    store.dev.spectrumData = body;
    store.dev.selectedPairIndex = 0;
    analysisNonce += 1;
  } catch (err) {
    if (reqId === activeSpectrumRequestId) {
      store.dev.wavAnalyzeError = err.message;
    }
  } finally {
    if (reqId === activeSpectrumRequestId) {
      store.dev.wavAnalyzeBusy = false;
      notify("dev_metrics");
    }
  }
}

export async function analyzeUploadedWav(file, targetHz = null, f2Hz = null) {
  if (!file) return;
  const reqId = ++activeSpectrumRequestId;
  store.dev.wavAnalyzeBusy = true;
  store.dev.wavAnalyzeError = null;
  lastUploadedWavFile = file;
  notify("dev_metrics");

  const qs = new URLSearchParams();
  qs.set("filename", file.name || "uploaded.wav");
  if (targetHz !== null && targetHz > 0) qs.set("target_hz", String(targetHz));
  if (f2Hz !== null && f2Hz > 0) qs.set("f2_hz", String(f2Hz));
  appendWavOverrideQuery(qs);

  try {
    const resp = await fetch(`/api/dev/analyze-wav?${qs.toString()}`, {
      method: "POST",
      headers: { "Content-Type": "application/octet-stream" },
      body: file,
    });
    const body = await resp.json().catch(() => ({}));
    if (reqId !== activeSpectrumRequestId) return;
    if (!resp.ok) {
      throw new Error(body.detail || `Failed to analyze uploaded WAV (HTTP ${resp.status})`);
    }
    revokeLocalAudioUrl();
    if (typeof URL !== "undefined" && typeof URL.createObjectURL === "function") {
      localAudioObjectUrl = URL.createObjectURL(file);
    }
    store.dev.selectedRunFilename = body.filename || `upload:${file.name}`;
    store.dev.spectrumData = body;
    store.dev.selectedPairIndex = 0;
    analysisNonce += 1;
  } catch (err) {
    if (reqId === activeSpectrumRequestId) {
      store.dev.wavAnalyzeError = err.message;
    }
  } finally {
    if (reqId === activeSpectrumRequestId) {
      store.dev.wavAnalyzeBusy = false;
      notify("dev_metrics");
    }
  }
}

let lastRunsSelectKey = "";
let lastWavsSelectKey = "";
let lastPairMetaKey = "";
let lastSpectrumRenderKey = "";
let devChartMode = "bars"; // "bars" | "spectrum"

function lookupToneDb(pair, explicitVal, targetHz) {
  if (explicitVal !== undefined && explicitVal !== null && Number.isFinite(Number(explicitVal))) {
    return Number(explicitVal);
  }
  const freqs = pair?.spectrum?.freqs_hz || [];
  const mags = pair?.spectrum?.magnitudes_db || [];
  if (!freqs.length || freqs.length !== mags.length) return 0.0;
  let bestIdx = 0;
  let bestDist = Infinity;
  for (let i = 0; i < freqs.length; i += 1) {
    const d = Math.abs(Number(freqs[i]) - Number(targetHz));
    if (d < bestDist) {
      bestDist = d;
      bestIdx = i;
    }
  }
  return Number(mags[bestIdx] || 0);
}

function buildKeyToneEntries(pair, isDark, normOffsetDb = 0) {
  if (pair?.analysis_mode === "single_tone") {
    const entries = [
      {
        key: "target",
        label: "Fundamental",
        hz: Number(pair.f1),
        fullLabel: `Fundamental (${pair.f1} Hz)`,
        db: Number(pair.signal_db ?? pair.f1_db ?? 0) - normOffsetDb,
        color: isDark ? "#4ade80" : "#15803d",
      },
    ];
    if (Number(pair.h2_bin || 0) > 0) {
      entries.push({
        key: "h2",
        label: "2f",
        hz: Number(pair.h2_bin),
        fullLabel: `2f Harmonic (${pair.h2_bin} Hz)`,
        db: lookupToneDb(pair, pair.h2_db, pair.h2_bin) - normOffsetDb,
        color: isDark ? "#fbbf24" : "#b45309",
      });
    }
    if (Number(pair.h3_bin || 0) > 0) {
      entries.push({
        key: "h3",
        label: "3f",
        hz: Number(pair.h3_bin),
        fullLabel: `3f Harmonic (${pair.h3_bin} Hz)`,
        db: lookupToneDb(pair, pair.h3_db, pair.h3_bin) - normOffsetDb,
        color: isDark ? "#38bdf8" : "#0369a1",
      });
    }
    entries.push({
      key: "noise",
      label: "Noise Floor",
      hz: null,
      fullLabel: "Noise Floor",
      db: Number(pair.noise_db || 0) - normOffsetDb,
      color: isDark ? "#94a3b8" : "#64748b",
    });
    return entries;
  }

  return [
    {
      key: "oae",
      label: `2f1-f2`,
      hz: Number(pair.oae_bin),
      fullLabel: `2f1-f2 (${pair.oae_bin} Hz)`,
      db: Number(pair.signal_db || 0) - normOffsetDb,
      color: isDark ? "#4ade80" : "#15803d",
    },
    {
      key: "f1",
      label: `f1`,
      hz: Number(pair.f1),
      fullLabel: `f1 (${pair.f1} Hz)`,
      db: lookupToneDb(pair, pair.f1_db, pair.f1) - normOffsetDb,
      color: isDark ? "#fbbf24" : "#b45309",
    },
    {
      key: "f2",
      label: `f2`,
      hz: Number(pair.f2),
      fullLabel: `f2 (${pair.f2} Hz)`,
      db: lookupToneDb(pair, pair.f2_db, pair.f2) - normOffsetDb,
      color: isDark ? "#38bdf8" : "#0369a1",
    },
    {
      key: "imd",
      label: `IMD`,
      hz: Number(pair.imd_bin),
      fullLabel: `IMD (${pair.imd_bin} Hz)`,
      db: lookupToneDb(pair, pair.imd_db, pair.imd_bin) - normOffsetDb,
      color: isDark ? "#f87171" : "#b91c1c",
    },
    {
      key: "noise",
      label: `Noise Floor`,
      hz: null,
      fullLabel: `Noise Floor`,
      db: Number(pair.noise_db || 0) - normOffsetDb,
      color: isDark ? "#94a3b8" : "#64748b",
    },
  ];
}

function updateOrCreateBarChart(canvas, entries, colors) {
  if (!canvas || typeof window.Chart === "undefined") return;
  const labels = entries.map((e) => (e.hz ? `${e.label} (${e.hz} Hz)` : e.label));
  const vals = entries.map((e) => e.db);
  const bgColors = entries.map((e) => e.color);

  // Destroy and recreate cleanly inside the renderKey gate so Chart.js v4 scales & labels always redraw on pair/run switches
  destroyDevCanvasChart("dev-fft-canvas");

  canvas._oaeChartMode = "bars";
  canvas._oaeChart = new window.Chart(canvas.getContext("2d"), {
    type: "bar",
    data: {
      labels,
      datasets: [
        {
          label: "Amplitude (dB)",
          data: vals,
          backgroundColor: bgColors,
          borderColor: bgColors,
          borderWidth: 1,
          borderRadius: 6,
          maxBarThickness: 56,
        },
      ],
    },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      animation: false,
      devicePixelRatio: getClippedDpr(),
      layout: { padding: { top: 22, bottom: 22 } },
      plugins: {
        legend: { display: false },
        oaeBarLabels: { textColor: colors.tickColor },
      },
      scales: {
        x: {
          ticks: { color: colors.tickColor, font: { weight: "600" } },
          grid: { display: false },
        },
        y: {
          beginAtZero: false,
          title: { display: true, text: "Amplitude (dB, |X|/N)", color: colors.tickColor },
          ticks: { color: colors.tickColor },
          grid: { color: colors.gridColor },
        },
      },
    },
    plugins: [barValueLabelPlugin],
  });
}

function updateOrCreateFftChart(canvas, pts, markers, noiseDb, colors, xRange = null) {
  if (!canvas || typeof window.Chart === "undefined") return;
  destroyDevCanvasChart("dev-fft-canvas");

  const minHz = xRange && Number.isFinite(xRange.minHz) ? xRange.minHz : 500;
  const maxHz = xRange && Number.isFinite(xRange.maxHz) ? xRange.maxHz : 6000;

  canvas._oaeChartMode = "spectrum";
  canvas._oaeChart = new window.Chart(canvas.getContext("2d"), {
    type: "line",
    data: {
      datasets: [
        {
          label: "Normalized Amplitude (dB)",
          data: pts,
          borderColor: colors.fftLineColor,
          borderWidth: 1.75,
          tension: 0.05,
          fill: false,
        },
      ],
    },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      animation: false,
      parsing: false,
      normalized: true,
      devicePixelRatio: getClippedDpr(),
      elements: {
        point: { radius: 0, hitRadius: 4 },
      },
      plugins: {
        legend: { display: false },
        oaeDevMarkers: {
          markers,
          noiseDb,
          noiseLineColor: colors.noiseLineColor,
        },
      },
      scales: {
        x: {
          type: "linear",
          min: minHz,
          max: maxHz,
          title: { display: true, text: "Frequency (Hz)", color: colors.tickColor },
          ticks: { color: colors.tickColor },
          grid: { color: colors.gridColor },
        },
        y: {
          title: { display: true, text: "Amplitude (dB, |X|/N)", color: colors.tickColor },
          ticks: { color: colors.tickColor },
          grid: { color: colors.gridColor },
        },
      },
    },
    plugins: [markerOverlayPlugin],
  });
}

function updateOrCreateWaveChart(canvas, minPts, maxPts, colors) {
  if (!canvas || typeof window.Chart === "undefined") return;
  const maxX = Math.max(1, minPts.length - 1);
  destroyDevCanvasChart("dev-wave-canvas");

  canvas._oaeChart = new window.Chart(canvas.getContext("2d"), {
    type: "line",
    data: {
      datasets: [
        {
          label: "Min",
          data: minPts,
          borderColor: colors.waveColor,
          borderWidth: 1,
          fill: false,
        },
        {
          label: "Max",
          data: maxPts,
          borderColor: colors.waveColor,
          borderWidth: 1,
          fill: false,
        },
      ],
    },
    options: {
      responsive: true,
      maintainAspectRatio: false,
      animation: false,
      parsing: false,
      normalized: true,
      devicePixelRatio: getClippedDpr(),
      elements: {
        point: { radius: 0, hitRadius: 4 },
      },
      plugins: { legend: { display: false } },
      scales: {
        x: {
          type: "linear",
          min: 0,
          max: maxX,
          display: false,
        },
        y: {
          suggestedMin: -1000,
          suggestedMax: 1000,
          title: { display: true, text: "PCM Amplitude", color: colors.tickColor },
          ticks: { color: colors.tickColor },
          grid: { color: colors.gridColor },
        },
      },
    },
  });
}

function formatRunTimestamp(tsMs) {
  const n = Number(tsMs);
  if (!Number.isFinite(n) || n <= 0) return "";
  try {
    const d = new Date(n);
    const hh = String(d.getHours()).padStart(2, "0");
    const mm = String(d.getMinutes()).padStart(2, "0");
    const ss = String(d.getSeconds()).padStart(2, "0");
    return `${hh}:${mm}:${ss}`;
  } catch (_) {
    return "";
  }
}

function formatSpectrumRangeLabel(minHz, maxHz) {
  const fmt = (hz) => (hz >= 1000 ? `${(hz / 1000).toFixed(hz % 1000 === 0 ? 0 : 1)}k` : `${Math.round(hz)}`);
  return `Spectrum (${fmt(minHz)}–${fmt(maxHz)} Hz)`;
}

function renderSpectrumAndWaveform() {
  const data = store.dev.spectrumData;
  const runSelect = document.getElementById("dev-run-select");
  if (runSelect) {
    const runs = store.dev.runs || [];
    const ephemKey =
      String(store.dev.selectedRunFilename || "").startsWith("upload:") ||
      String(store.dev.selectedRunFilename || "").startsWith("wav:")
        ? store.dev.selectedRunFilename
        : "";
    const selectKey = `${runs.map((r) => `${r.filename}:${r.timestamp_ms || 0}`).join("|")}|${ephemKey}`;
    if (selectKey !== lastRunsSelectKey) {
      lastRunsSelectKey = selectKey;
      const optionsHtml = [];
      if (ephemKey) {
        const label = ephemKey.startsWith("upload:")
          ? `[UPLOADED WAV] ${data?.patient_id || ephemKey.slice(7)}`
          : `[SAVED WAV] ${data?.patient_id || ephemKey.slice(4)}`;
        optionsHtml.push(`<option value="${escapeHtml(ephemKey)}">${escapeHtml(label)}</option>`);
      }
      if (runs.length) {
        for (const r of runs) {
          const timeStr = formatRunTimestamp(r.timestamp_ms);
          const earLabel = String(r.ear || "").toUpperCase();
          const prefix = r.run_type === "tone_test" ? "[TONE] " : "";
          const label = timeStr
            ? `${prefix}${r.patient_id} (${earLabel}) — ${timeStr} — ${r.filename}`
            : `${prefix}${r.patient_id} (${earLabel}) — ${r.filename}`;
          optionsHtml.push(`<option value="${escapeHtml(r.filename)}">${escapeHtml(label)}</option>`);
        }
      } else if (!ephemKey) {
        optionsHtml.push('<option value="">No --dev-telemetry runs recorded yet</option>');
      }
      runSelect.innerHTML = optionsHtml.join("");
    }
    if (store.dev.selectedRunFilename && runSelect.value !== store.dev.selectedRunFilename) {
      runSelect.value = store.dev.selectedRunFilename;
    }
  }

  const wavSelect = document.getElementById("dev-wav-select");
  if (wavSelect) {
    const wavs = store.dev.wavs || [];
    const wavKey = wavs.map((w) => `${w.filename}:${w.timestamp_ms || 0}`).join("|");
    if (wavKey !== lastWavsSelectKey) {
      lastWavsSelectKey = wavKey;
      const prev = wavSelect.value;
      wavSelect.innerHTML = wavs.length
        ? wavs
            .map((w) => {
              const t = formatRunTimestamp(w.timestamp_ms);
              const kb = Math.max(1, Math.round((Number(w.size_bytes) || 0) / 1024));
              return `<option value="${escapeHtml(w.filename)}">${escapeHtml(w.filename)}${t ? ` (${t}, ${kb} KB)` : ""}</option>`;
            })
            .join("")
        : '<option value="">No saved .wav files in results/</option>';
      if (prev && wavs.some((w) => w.filename === prev)) {
        wavSelect.value = prev;
      }
    }
  }

  const wavErr = document.getElementById("dev-wav-error");
  if (wavErr) {
    wavErr.classList.toggle("hidden", !store.dev.wavAnalyzeError);
    wavErr.textContent = store.dev.wavAnalyzeError || "";
  }
  const analyzeSavedBtn = document.getElementById("btn-dev-analyze-saved");
  if (analyzeSavedBtn) {
    analyzeSavedBtn.disabled = Boolean(store.dev.wavAnalyzeBusy) || !(store.dev.wavs || []).length;
    analyzeSavedBtn.textContent = store.dev.wavAnalyzeBusy ? "Analyzing..." : "Analyze WAV";
  }
  const uploadBtn = document.getElementById("btn-dev-upload-wav");
  if (uploadBtn) {
    uploadBtn.disabled = Boolean(store.dev.wavAnalyzeBusy);
  }

  const pairTabs = document.getElementById("dev-pair-tabs");
  const metricsEl = document.getElementById("dev-pair-metrics");
  const wavAudio = document.getElementById("dev-pair-audio");
  const wavLink = document.getElementById("dev-pair-wav-dl");

  const pairs = data?.pairs || [];
  const legendEl = document.getElementById("dev-fft-legend");
  if (!pairs.length) {
    if (lastPairMetaKey !== "empty") {
      lastPairMetaKey = "empty";
      if (pairTabs) pairTabs.innerHTML = "";
      if (legendEl) legendEl.innerHTML = "";
      if (metricsEl) {
        metricsEl.innerHTML =
          '<p class="muted">Run a screening or tone test while Developer Mode is active, or select/upload a WAV file to inspect FFT spectra, harmonics, and waveforms.</p>';
      }
      releaseAudioElement(wavAudio);
      if (wavLink) wavLink.classList.add("hidden");
    }
    destroyDevCanvasChart("dev-fft-canvas");
    destroyDevCanvasChart("dev-wave-canvas");
    lastSpectrumRenderKey = "";
    return;
  }

  const idx = Math.min(Math.max(0, store.dev.selectedPairIndex || 0), pairs.length - 1);
  const pair = pairs[idx];
  const sampleRate = Math.max(1, Number(data?.sample_rate || 48000));
  const normOffsetDb = 20 * Math.log10(sampleRate);
  const runType = data?.run_type || "screening";
  const isBenchRun = runType === "tone_test" || runType === "wav_analysis" || Boolean(pair.analysis_mode);
  const freqsArr = pair?.spectrum?.freqs_hz || [];
  const specMinHz = freqsArr.length ? Math.floor(Math.min(500, Number(freqsArr[0])) / 50) * 50 : (isBenchRun ? 50 : 500);
  const specMaxHz = freqsArr.length
    ? Math.ceil(Number(freqsArr[freqsArr.length - 1]) / 500) * 500
    : (isBenchRun ? Math.min(Math.floor(sampleRate / 2), 10000) : 6000);

  const specBtn = document.getElementById("dev-mode-spectrum-btn");
  if (specBtn) {
    specBtn.textContent = formatSpectrumRangeLabel(specMinHz, specMaxHz);
  }

  const pairMetaKey = `${store.dev.selectedRunFilename}:${analysisNonce}:${idx}:${pairs.length}:${sampleRate}:${pair.wav_file || ""}:${localAudioObjectUrl || ""}:${pair.segments_used}:${pair.segments_rejected ?? 0}:${pair.overrides_applied ? 1 : 0}`;
  if (pairMetaKey !== lastPairMetaKey) {
    lastPairMetaKey = pairMetaKey;
    if (pairTabs) {
      if (isBenchRun) {
        const earTag = String(data?.ear || "wav").toUpperCase();
        const modeDesc =
          pair.analysis_mode === "dual_tone"
            ? `${earTag}: ${pair.f1} Hz + ${pair.f2} Hz`
            : `${earTag}: ${pair.f1} Hz @ ${sampleRate} Hz`;
        pairTabs.innerHTML = `<button type="button" class="btn btn-sm btn-primary dev-pair-btn" data-idx="0">${escapeHtml(modeDesc)}</button>`;
      } else {
        pairTabs.innerHTML = pairs
          .map(
            (p, i) =>
              `<button type="button" class="btn btn-sm ${i === idx ? "btn-primary" : "btn-outline"} dev-pair-btn" data-idx="${i}">Pair ${
                p.pair_index
              }: ${p.f2} Hz</button>`
          )
          .join("");
      }
    }

    if (metricsEl) {
      const clipBadge =
        Number(pair.clipped_samples || 0) > 0
          ? `<span class="badge badge-danger">${pair.clipped_samples} Clipped</span>`
          : `<span class="badge badge-success">0 Clipped</span>`;
      const rejectBadge =
        pair.segments_used === 0
          ? `<span class="badge badge-warning">All segments rejected (&gt; Amp Check) — raw block shown</span>`
          : "";
      const dspSegBadge = pair.overrides_applied
        ? `<span class="badge ${pair.pass ? "badge-success" : "badge-danger"}">${pair.pass ? "DSP PASS" : "DSP FAIL"}</span>`
          + `<span class="badge badge-neutral">Segments: ${pair.segments_used} used / ${pair.segments_rejected ?? 0} rejected</span>`
        : "";
      const normSignalDb = Number(pair.signal_db || 0) - normOffsetDb;
      const peakBadge =
        typeof pair.measured_peak_hz === "number" && Number.isFinite(pair.measured_peak_hz)
          ? `<span class="badge badge-info">Peak Freq: ${Number(pair.measured_peak_hz).toFixed(1)} Hz</span>`
          : "";
      const thdBadge =
        isBenchRun && pair.analysis_mode !== "dual_tone" && typeof pair.thd_percent === "number"
          ? `<span class="badge badge-neutral">THD: ${Number(pair.thd_percent).toFixed(2)}%</span>`
          : "";
      const imd3Badge =
        pair.analysis_mode === "dual_tone" && typeof pair.imd3_dbc === "number"
          ? `<span class="badge badge-neutral">IMD3: ${Number(pair.imd3_dbc).toFixed(1)} dBc (OAE SNR ${Number(pair.oae_snr_db ?? pair.snr_db ?? 0).toFixed(1)} dB)</span>`
          : "";
      const latencyBadge =
        typeof pair.latency_ms === "number" && Number.isFinite(pair.latency_ms) && pair.latency_ms >= 0
          ? `<span class="badge badge-neutral">Latency: ${Number(pair.latency_ms).toFixed(1)} ms</span>`
          : "";
      const sigLabel =
        isBenchRun && pair.analysis_mode !== "dual_tone"
          ? `Fund (${pair.f1} Hz)`
          : isBenchRun && pair.oae_bin
            ? `2f1-f2 (${pair.oae_bin} Hz)`
            : "Signal";
      metricsEl.innerHTML = `
        ${peakBadge}
        <span class="badge badge-info">Peak: ${Number(pair.peak_dbfs).toFixed(1)} dBFS</span>
        <span class="badge badge-neutral">RMS: ${Number(pair.rms_dbfs).toFixed(1)} dBFS</span>
        ${clipBadge}
        <span class="badge badge-neutral">${sigLabel}: ${normSignalDb.toFixed(1)} dB | SNR: ${Number(pair.snr_db).toFixed(1)} dB</span>
        ${thdBadge}
        ${imd3Badge}
        ${latencyBadge}
        ${dspSegBadge}
        ${rejectBadge}
      `;
    }

    const wavFilename = pair.wav_file ? String(pair.wav_file).split("/").pop() : "";
    if (localAudioObjectUrl && wavAudio && wavLink) {
      if (wavAudio.getAttribute("src") !== localAudioObjectUrl) {
        releaseAudioElement(wavAudio);
        wavAudio.setAttribute("src", localAudioObjectUrl);
      }
      wavLink.href = localAudioObjectUrl;
      wavLink.download = data?.patient_id || "uploaded.wav";
      wavLink.classList.remove("hidden");
    } else if (wavFilename && wavAudio && wavLink) {
      const wavUrl = `/api/dev/wav/${encodeURIComponent(wavFilename)}`;
      if (wavAudio.getAttribute("src") !== wavUrl) {
        releaseAudioElement(wavAudio);
        wavAudio.setAttribute("src", wavUrl);
      }
      wavLink.href = wavUrl;
      wavLink.download = wavFilename;
      wavLink.classList.remove("hidden");
    } else if (wavAudio && wavLink) {
      releaseAudioElement(wavAudio);
      wavLink.classList.add("hidden");
    }
  }

  // Lazy chart initialization: never instantiate charts while #panel-dev is hidden (display: none)
  if (!isDevPanelVisible()) {
    return;
  }

  if (typeof window.Chart === "undefined") {
    return;
  }

  const theme = getEffectiveTheme();
  const renderKey = `${store.dev.selectedRunFilename}:${analysisNonce}:${idx}:${sampleRate}:${theme}:${devChartMode}:${specMinHz}:${specMaxHz}:${pair.f1}:${pair.measured_peak_hz ?? ""}`;
  if (renderKey === lastSpectrumRenderKey) return;
  lastSpectrumRenderKey = renderKey;

  const isDark = theme === "dark";
  const colors = {
    gridColor: isDark ? "#334155" : "#e2e8f0",
    tickColor: isDark ? "#cbd5e1" : "#334155",
    fftLineColor: isDark ? "#2dd4bf" : "#0f766e",
    waveColor: isDark ? "#38bdf8" : "#0369a1",
    noiseLineColor: isDark ? "#94a3b8" : "#64748b",
  };

  const entries = buildKeyToneEntries(pair, isDark, normOffsetDb);
  if (legendEl) {
    legendEl.innerHTML = entries
      .map(
        (e) =>
          `<span class="fft-legend-chip"><span class="fft-dot" style="background:${e.color};"></span><span>${escapeHtml(
            e.fullLabel
          )}: <strong>${e.db.toFixed(1)} dB</strong></span></span>`
      )
      .join("");
  }

  const fftCanvas = document.getElementById("dev-fft-canvas");
  if (fftCanvas) {
    if (devChartMode === "bars") {
      updateOrCreateBarChart(fftCanvas, entries, colors);
    } else if (pair.spectrum && Array.isArray(pair.spectrum.freqs_hz) && pair.spectrum.freqs_hz.length > 0) {
      const freqs = pair.spectrum.freqs_hz;
      const mags = pair.spectrum.magnitudes_db || [];
      const pts = freqs.map((hz, i) => ({ x: Number(hz), y: Number(mags[i]) - normOffsetDb }));
      const markers = entries
        .filter((e) => e.hz !== null && e.hz > 0)
        .map((e) => ({ hz: e.hz, color: e.color }));
      updateOrCreateFftChart(
        fftCanvas,
        pts,
        markers,
        Number(pair.noise_db || 0) - normOffsetDb,
        colors,
        { minHz: specMinHz, maxHz: specMaxHz }
      );
    } else {
      destroyDevCanvasChart("dev-fft-canvas");
    }
  }

  const waveCanvas = document.getElementById("dev-wave-canvas");
  if (waveCanvas) {
    if (pair.waveform) {
      const { minPts, maxPts } = decimateEnvelopePoints(pair.waveform.min, pair.waveform.max, 400);
      updateOrCreateWaveChart(waveCanvas, minPts, maxPts, colors);
    } else {
      destroyDevCanvasChart("dev-wave-canvas");
    }
  }
}

let lastRenderedToneKey = "";

function renderToneTestPanel() {
  const hwWarn = document.getElementById("dev-tone-hw-warn");
  const runBtn = document.getElementById("btn-run-tone-test");
  const errBox = document.getElementById("dev-tone-error");
  const resBox = document.getElementById("dev-tone-result");

  const hwConnected = Boolean(store.audioDevice.connected);
  const busy = store.dev.toneTestBusy || store.activeSession.state === "running";
  if (hwWarn) hwWarn.classList.toggle("hidden", hwConnected);
  if (runBtn) {
    runBtn.disabled = !hwConnected || busy;
    runBtn.textContent = store.dev.toneTestBusy ? "Running Tone Test..." : "Run Live Tone Test";
  }

  if (errBox) {
    errBox.classList.toggle("hidden", !store.dev.toneTestError);
    errBox.textContent = store.dev.toneTestError || "";
  }

  if (!resBox) return;
  const res = store.dev.toneTestResult;
  const toneKey = res
    ? `${res.wav_filename || ""}:${res.measured_peak_hz}:${res.rms_dbfs}:${res.latency_ms}:${res.amplitude_applied}`
    : "";

  if (toneKey === lastRenderedToneKey) {
    return;
  }
  lastRenderedToneKey = toneKey;

  // Release any previous <audio> media decoder resources before changing or clearing DOM
  releaseAudioElement(resBox.querySelector("audio"));

  if (!res) {
    resBox.classList.add("hidden");
    resBox.innerHTML = "";
    return;
  }

  resBox.classList.remove("hidden");
  const wavUrl = res.wav_filename ? `/api/dev/wav/${encodeURIComponent(res.wav_filename)}` : "";
  const snrChip =
    typeof res.snr_db === "number" && Number.isFinite(res.snr_db)
      ? `<span class="badge badge-neutral">SNR: ${Number(res.snr_db).toFixed(1)} dB</span>`
      : "";
  const thdChip =
    typeof res.thd_percent === "number" && Number.isFinite(res.thd_percent)
      ? `<span class="badge badge-neutral">THD: ${Number(res.thd_percent).toFixed(2)}%</span>`
      : "";
  resBox.innerHTML = `
    <div class="dev-metrics-row" style="margin-bottom:0.65rem;">
      <span class="badge badge-info">Peak Freq: ${Number(res.measured_peak_hz).toFixed(1)} Hz</span>
      <span class="badge badge-neutral">RMS: ${Number(res.rms_dbfs).toFixed(1)} dBFS</span>
      <span class="badge badge-neutral">Peak: ${Number(res.peak_dbfs).toFixed(1)} dBFS</span>
      <span class="badge ${res.clipped_samples > 0 ? "badge-danger" : "badge-success"}">${res.clipped_samples} Clipped</span>
      <span class="badge badge-neutral">Latency: ${Number(res.latency_ms).toFixed(1)} ms</span>
      <span class="badge badge-neutral">Amp Applied: ${Number(res.amplitude_applied).toFixed(2)}</span>
      ${snrChip}
      ${thdChip}
    </div>
    ${
      wavUrl
        ? `<div class="wav-player-row">
             <audio controls src="${wavUrl}"></audio>
             <a class="btn btn-outline btn-sm" href="${wavUrl}" download="${escapeHtml(res.wav_filename)}">Download WAV</a>
             <button type="button" class="btn btn-primary btn-sm dev-tone-inspect-btn" data-dev-file="${escapeHtml(res.dev_filename || "")}" data-wav-file="${escapeHtml(res.wav_filename)}" data-target-hz="${escapeHtml(res.target_hz ?? "")}">Inspect FFT &amp; Waveform</button>
           </div>`
        : ""
    }
  `;
}

function renderOverridesForm() {
  const cb = document.getElementById("dev-use-overrides");
  if (cb) cb.checked = Boolean(store.settings.dev_overrides_enabled);

  const ov = store.settings.dev_overrides || {};
  const cfg = store.config || {};
  const map = {
    "ov-snr": ov.snr_threshold_db ?? cfg.snr_threshold_db ?? 7.0,
    "ov-tone-sec": ov.constant_tone_seconds ?? cfg.constant_tone_seconds ?? 6,
    "ov-min-freqs": ov.pass_rule_min_frequencies ?? cfg.pass_rule_min_frequencies ?? 3,
    "ov-amp": ov.amp_threshold ?? cfg.amp_threshold ?? 11700,
    "ov-art": ov.art_threshold_db ?? cfg.art_threshold_db ?? 4.0,
  };
  for (const [id, val] of Object.entries(map)) {
    const input = document.getElementById(id);
    if (input && document.activeElement !== input) {
      input.value = val;
    }
  }
}

let lastRenderedLogSeq = 0;
let lastLogResetCount = -1;
let consoleRafId = null;

function flushConsoleDrawerFrame() {
  consoleRafId = null;
  if (!store.dev.consoleOpen) return;

  const logEl = document.getElementById("dev-console-log");
  if (!logEl) return;

  const logs = store.dev.consoleLogs || [];
  if (store.dev.logResetCount !== lastLogResetCount) {
    lastLogResetCount = store.dev.logResetCount;
    lastRenderedLogSeq = 0;
    logEl.textContent = "";
  }

  if (!logs.length) {
    if (!logEl.dataset.empty) {
      logEl.textContent = "No live telemetry events logged in this browser session yet.";
      logEl.dataset.empty = "1";
    }
    return;
  }

  if (logEl.dataset.empty) {
    logEl.textContent = "";
    delete logEl.dataset.empty;
  }

  const fragment = document.createDocumentFragment();
  let appended = 0;
  for (let i = 0; i < logs.length; i += 1) {
    const entry = logs[i];
    if (entry.seq <= lastRenderedLogSeq) continue;
    const row = document.createElement("div");
    row.textContent = `[${entry.ts}] [${entry.kind}] ${entry.text}`;
    fragment.appendChild(row);
    lastRenderedLogSeq = entry.seq;
    appended += 1;
  }

  if (appended > 0) {
    logEl.appendChild(fragment);
    while (logEl.childElementCount > 300 && logEl.firstChild) {
      logEl.removeChild(logEl.firstChild);
    }
    logEl.scrollTop = logEl.scrollHeight;
  }
}

function renderConsoleDrawer() {
  const body = document.getElementById("dev-console-body");
  const toggleBtn = document.getElementById("btn-toggle-console");
  if (body) body.classList.toggle("hidden", !store.dev.consoleOpen);
  if (toggleBtn) toggleBtn.textContent = store.dev.consoleOpen ? "Hide Console" : "Show Console";

  if (!store.dev.consoleOpen) {
    return;
  }

  if (consoleRafId === null) {
    consoleRafId = requestAnimationFrame(flushConsoleDrawerFrame);
  }
}

export function renderDev() {
  if (!store.settings.dev_mode) return;
  renderSpectrumAndWaveform();
  renderToneTestPanel();
  renderOverridesForm();
  renderConsoleDrawer();
}

export function initDev() {
  document.getElementById("btn-dev-refresh-runs").addEventListener("click", () => {
    fetchDevRuns({ selectLatest: true });
  });
  document.getElementById("dev-run-select").addEventListener("change", (e) => {
    const val = e.target.value;
    if (!val) return;
    if (val.startsWith("wav:")) {
      analyzeSavedWav(val.slice(4), readOptionalWavFreq("dev-wav-target-hz"), readOptionalWavFreq("dev-wav-f2-hz"));
    } else if (!val.startsWith("upload:")) {
      loadDevSpectrum(val);
    }
  });

  document.getElementById("btn-dev-analyze-saved")?.addEventListener("click", () => {
    const sel = document.getElementById("dev-wav-select");
    if (sel && sel.value) {
      analyzeSavedWav(sel.value, readOptionalWavFreq("dev-wav-target-hz"), readOptionalWavFreq("dev-wav-f2-hz"));
    }
  });

  const wavUploadInput = document.getElementById("dev-wav-upload");
  document.getElementById("btn-dev-upload-wav")?.addEventListener("click", () => {
    if (wavUploadInput) {
      wavUploadInput.value = "";
      wavUploadInput.click();
    }
  });
  wavUploadInput?.addEventListener("change", (e) => {
    const file = e.target?.files?.[0];
    if (file) {
      analyzeUploadedWav(file, readOptionalWavFreq("dev-wav-target-hz"), readOptionalWavFreq("dev-wav-f2-hz"));
    }
  });

  document.getElementById("dev-tone-result")?.addEventListener("click", (e) => {
    const btn = e.target.closest(".dev-tone-inspect-btn");
    if (!btn) return;
    const devFile = btn.dataset.devFile;
    const wavFile = btn.dataset.wavFile;
    const targetHz = btn.dataset.targetHz ? Number(btn.dataset.targetHz) : null;
    if (devFile) {
      fetchDevRuns({ preferredFilename: devFile });
    } else if (wavFile) {
      analyzeSavedWav(wavFile, targetHz);
    }
    document.getElementById("panel-dev")?.scrollIntoView?.({ behavior: "smooth", block: "start" });
  });

  // Single delegated listener for pair selection tabs
  document.getElementById("dev-pair-tabs").addEventListener("click", (e) => {
    const btn = e.target.closest(".dev-pair-btn");
    if (!btn) return;
    store.dev.selectedPairIndex = Number(btn.dataset.idx);
    notify("dev_metrics");
  });

  // Bar Chart vs Continuous Spectrum toggle
  document.getElementById("dev-chart-mode-tabs").addEventListener("click", (e) => {
    const btn = e.target.closest(".dev-mode-btn");
    if (!btn) return;
    const mode = btn.dataset.mode === "spectrum" ? "spectrum" : "bars";
    if (mode === devChartMode) return;
    devChartMode = mode;
    document.querySelectorAll("#dev-chart-mode-tabs .dev-mode-btn").forEach((b) => {
      const active = b.dataset.mode === devChartMode;
      b.classList.toggle("btn-primary", active);
      b.classList.toggle("btn-outline", !active);
    });
    notify("dev_metrics");
  });

  // Tone Test Form
  document.getElementById("dev-tone-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    store.dev.toneTestBusy = true;
    store.dev.toneTestError = null;
    notify("dev_tone");

    const channel = document.getElementById("tone-channel").value;
    const freqHz = Number(document.getElementById("tone-freq").value);
    const f2Raw = document.getElementById("tone-f2").value.trim();
    const f2Hz = f2Raw ? Number(f2Raw) : null;
    const durationS = Number(document.getElementById("tone-duration").value);
    const amplitude = Number(document.getElementById("tone-amp").value);

    try {
      const resp = await fetch("/api/dev/tone-test", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          channel,
          freq_hz: freqHz,
          f2_hz: f2Hz,
          duration_s: durationS,
          amplitude,
        }),
      });
      const body = await resp.json().catch(() => ({}));
      if (!resp.ok) {
        throw new Error(body.detail || `Tone test failed (HTTP ${resp.status})`);
      }
      store.dev.toneTestResult = body;
      if (body.dev_filename) {
        await fetchDevRuns({ preferredFilename: body.dev_filename });
      } else if (body.wav_filename) {
        await analyzeSavedWav(body.wav_filename, freqHz);
      }
    } catch (err) {
      store.dev.toneTestError = err.message;
    } finally {
      store.dev.toneTestBusy = false;
      notify("dev_tone");
    }
  });

  // Parameter Overrides
  const readOverridesFromInputs = () => ({
    snr_threshold_db: Number(document.getElementById("ov-snr").value),
    constant_tone_seconds: Number(document.getElementById("ov-tone-sec").value),
    pass_rule_min_frequencies: Number(document.getElementById("ov-min-freqs").value),
    amp_threshold: Number(document.getElementById("ov-amp").value),
    art_threshold_db: Number(document.getElementById("ov-art").value),
  });

  document.getElementById("dev-use-overrides").addEventListener("change", (e) => {
    updateSettings({
      dev_overrides_enabled: Boolean(e.target.checked),
      dev_overrides: readOverridesFromInputs(),
    });
    reanalyzeCurrentWavIfActive();
  });

  ["ov-snr", "ov-tone-sec", "ov-min-freqs", "ov-amp", "ov-art"].forEach((id) => {
    document.getElementById(id).addEventListener("change", () => {
      updateSettings({ dev_overrides: readOverridesFromInputs() });
      if (store.settings.dev_overrides_enabled && (id === "ov-snr" || id === "ov-amp" || id === "ov-art")) {
        reanalyzeCurrentWavIfActive();
      }
    });
  });

  document.getElementById("btn-reset-overrides").addEventListener("click", () => {
    updateSettings({ dev_overrides_enabled: false, dev_overrides: {} });
    reanalyzeCurrentWavIfActive();
  });

  // Console Drawer
  document.getElementById("btn-toggle-console").addEventListener("click", () => {
    store.dev.consoleOpen = !store.dev.consoleOpen;
    notify("dev_logs");
  });
  document.getElementById("btn-clear-console").addEventListener("click", () => {
    clearDevLogs();
    notify("dev_logs");
  });
}

export function clearDevChartsBeforeThemeSwap() {
  lastSpectrumRenderKey = "";
}
