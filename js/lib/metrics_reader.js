// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron

import * as MetricsOffsets from './metrics_offsets.js';
import { calculateAllControlIndices } from './ring_cursor_offsets.js';

const ADD_METRIC_OFFSETS = {
  oscOutMessagesSent: MetricsOffsets.OSC_OUT_MESSAGES_SENT,
  oscOutBytesSent: MetricsOffsets.OSC_OUT_BYTES_SENT,
};

/**
 * Reads and aggregates metrics from SharedArrayBuffer or snapshot buffers
 */
export class MetricsReader {
  #guestMetrics = {};
  #sharedBuffer;
  #arenaBase;
  #bufferConstants;
  #mode;

  // Cached views (SAB mode only)
  #atomicView;
  #metricsView;
  #controlIndices;

  // Cached snapshot buffer (postMessage mode)
  #cachedSnapshotBuffer = null;

  // Merged array: the C++ struct's words from the SAB/snapshot (SAB_METRICS_WORDS), the context's own written over
  // 50-52 and from 80, the guest's from GUEST_METRICS_BASE
  #mergedArray = new Uint32Array(MetricsOffsets.MERGED_ARRAY_SIZE);
  #mergedDV = new DataView(this.#mergedArray.buffer);

  /**
   * @param {Object} options
   * @param {string} options.mode - 'sab' or 'postMessage'
   * @param {SharedArrayBuffer} [options.sharedBuffer] - Required for SAB mode
   * @param {number} [options.arenaBase] - Required for SAB mode
   * @param {Object} [options.bufferConstants] - Buffer layout constants
   */
  /*
   * `guestMetrics` is the guest's declaration: name -> {slot, type, ...}.
   * Empty means the guest exposes none, which is a normal state, not a
   * degraded one.
   */
  constructor(options = {}) {
    this.#guestMetrics = options.guestMetrics || {};
    this.#mode = options.mode || 'sab';
    this.#sharedBuffer = options.sharedBuffer || null;
    this.#arenaBase = options.arenaBase || 0;
    this.#bufferConstants = options.bufferConstants || null;
  }

  /**
   * Initialize shared views (SAB mode only)
   * Call after receiving bufferConstants from worklet
   */
  initSharedViews(sharedBuffer, arenaBase, bufferConstants) {
    this.#sharedBuffer = sharedBuffer;
    this.#arenaBase = arenaBase;
    this.#bufferConstants = bufferConstants;

    if (this.#mode === 'sab' && sharedBuffer && bufferConstants) {
      // Atomic view for reading control pointers
      this.#atomicView = new Int32Array(sharedBuffer);
      this.#controlIndices = calculateAllControlIndices(arenaBase, bufferConstants.RING_CURSORS_START);

      // Cache metrics view for efficient reads
      const metricsBase = arenaBase + bufferConstants.METRICS_START;
      this.#metricsView = new Uint32Array(
        sharedBuffer,
        metricsBase,
        bufferConstants.METRICS_SIZE / 4
      );
    }
  }

  /**
   * The metrics history's words (metrics_history.js): the arena's region in
   * SAB mode; in postMessage mode the copy the worklet's snapshot carries
   * after the metrics and the guest's window. Null before either is there.
   * @returns {Uint32Array|null}
   */
  historyWords() {
    const bc = this.#bufferConstants;
    if (!bc || !bc.METRICS_HISTORY_SIZE) return null;
    if (this.#mode === 'sab') {
      if (!this.#sharedBuffer) return null;
      return new Uint32Array(this.#sharedBuffer, this.#arenaBase + bc.METRICS_HISTORY_START, bc.METRICS_HISTORY_SIZE >> 2);
    }
    const snap = this.#cachedSnapshotBuffer;
    const at = bc.METRICS_SIZE + bc.GUEST_WINDOW_SIZE;
    if (!snap || snap.byteLength < at + bc.METRICS_HISTORY_SIZE) return null;
    return new Uint32Array(snap, at, bc.METRICS_HISTORY_SIZE >> 2);
  }

  /**
   * Update cached snapshot buffer (postMessage mode)
   * @param {ArrayBuffer} buffer - Snapshot from worklet
   */
  updateSnapshot(buffer) {
    this.#cachedSnapshotBuffer = buffer;
  }

  /**
   * Get the cached snapshot buffer
   * @returns {ArrayBuffer|null}
   */
  getSnapshotBuffer() {
    return this.#cachedSnapshotBuffer;
  }

  /**
   * Get the metrics view (for direct access)
   * @returns {Uint32Array|null}
   */
  getMetricsView() {
    return this.#metricsView;
  }

  /**
   * Add to a metric in SharedArrayBuffer
   * @param {string} metric - Metric name
   * @param {number} [amount=1] - Amount to add
   */
  addMetric(metric, amount = 1) {
    if (!this.#metricsView) {
      return;
    }

    const offset = ADD_METRIC_OFFSETS[metric];
    if (offset !== undefined) {
      Atomics.add(this.#metricsView, offset, amount);
    }
  }

  /**
   * Gather all metrics as a named object.
   * Uses updateMergedArray() as the single read path, then builds named properties.
   * @param {Object} context - Context with additional metric sources
   * @returns {Object} Combined metrics
   */
  gatherMetrics(context = {}) {
    // Single read path: populate the flat merged array from SAB/snapshot + context
    this.updateMergedArray(context);
    const m = this.#mergedArray;

    const metrics = {
      // engine metrics
      engineProcessCount: m[MetricsOffsets.ENGINE_PROCESS_COUNT],
      engineMessagesProcessed: m[MetricsOffsets.ENGINE_MESSAGES_PROCESSED],
      engineMessagesDropped: m[MetricsOffsets.ENGINE_MESSAGES_DROPPED],
      engineSchedulerDepth: m[MetricsOffsets.ENGINE_SCHEDULER_DEPTH],
      engineSchedulerPeakDepth: m[MetricsOffsets.ENGINE_SCHEDULER_PEAK_DEPTH],
      engineSchedulerDropped: m[MetricsOffsets.ENGINE_SCHEDULER_DROPPED],
      engineSequenceGaps: m[MetricsOffsets.ENGINE_SEQUENCE_GAPS],
      engineSchedulerLates: m[MetricsOffsets.ENGINE_SCHEDULER_LATES],
      engineSchedulerMaxLateMs: m[MetricsOffsets.ENGINE_SCHEDULER_MAX_LATE_MS],
      engineSchedulerLastLateMs: m[MetricsOffsets.ENGINE_SCHEDULER_LAST_LATE_MS],
      engineSchedulerLastLateTick: m[MetricsOffsets.ENGINE_SCHEDULER_LAST_LATE_TICK],
      engineSchedulerCapacity: m[MetricsOffsets.SCHEDULER_CAPACITY],
      engineSchedulerPoolBytes: m[MetricsOffsets.SCHEDULER_POOL_BYTES],
      // the guest's pool and the rust heap (shared C++, at the metrics flush)
      guestPoolUsedBytes: m[MetricsOffsets.GUEST_POOL_USED_BYTES],
      guestPoolPeakBytes: m[MetricsOffsets.GUEST_POOL_PEAK_BYTES],
      // frames an egress ring refused, for want of room or for their size (0 in a healthy engine)
      egressFramesRefused: m[MetricsOffsets.EGRESS_FRAMES_REFUSED],
      // deliveries the native gateway's transport could not make (0 on the web, and in a healthy engine)
      egressFramesUndelivered: m[MetricsOffsets.EGRESS_FRAMES_UNDELIVERED],
      // the engine's clock: against the host's wall (µs, signed) and how often anchored afresh
      clockDriftUs: m[MetricsOffsets.CLOCK_DRIFT_US] | 0,
      clockAnchors: m[MetricsOffsets.CLOCK_ANCHORS],
      // its settle after the last anchor: settled while clockSettles equals clockAnchors
      clockSettles: m[MetricsOffsets.CLOCK_SETTLES],
      clockSettleMoveUs: m[MetricsOffsets.CLOCK_SETTLE_MOVE_US] | 0,
      clockSettleBlocks: m[MetricsOffsets.CLOCK_SETTLE_BLOCKS],
      // timed events dropped as later than the host allows (0 unless a host set a limit)
      engineSchedulerLateDropped: m[MetricsOffsets.SCHEDULER_LATE_DROPPED],
      // cues the cue port's rate limit dropped (0 on the web, which has no cue port)
      cuesDropped: m[MetricsOffsets.CUES_DROPPED],
      // how the device kept time, as the native processor sees it (0 on the web)
      deviceMissedCycles: m[MetricsOffsets.DEVICE_MISSED_CYCLES],
      deviceClockJumps: m[MetricsOffsets.DEVICE_CLOCK_JUMPS],
      deviceClockJumpFrames: m[MetricsOffsets.DEVICE_CLOCK_JUMP_FRAMES],
      silentCallbacks: m[MetricsOffsets.SILENT_CALLBACKS],
      callbackGapRecentUs: m[MetricsOffsets.CALLBACK_GAP_RECENT_US],
      callbackGapMaxUs: m[MetricsOffsets.CALLBACK_GAP_MAX_US],
      // the parameter table: entries, changes to that set, values moved, what was refused
      paramsLive: m[MetricsOffsets.PARAMS_LIVE],
      paramsGeneration: m[MetricsOffsets.PARAMS_GENERATION],
      paramMoves: m[MetricsOffsets.PARAM_MOVES],
      paramsRefused: m[MetricsOffsets.PARAMS_REFUSED],
      // which subsystems the engine has (bits named by the schema's engineSubsystems.bits)
      engineSubsystems: m[MetricsOffsets.SUBSYSTEMS],
      rustHeapUsedBytes: m[MetricsOffsets.RUST_HEAP_USED_BYTES],
      rustHeapFallbacks: m[MetricsOffsets.RUST_HEAP_FALLBACKS],
      // the guest's mallocs (shared C++, at the metrics flush; counted on the web)
      guestMallocBytes: m[MetricsOffsets.GUEST_MALLOC_BYTES],
      guestMallocsProcessing: m[MetricsOffsets.GUEST_MALLOCS_PROCESSING],
      // the whole program's mallocs after boot (shared C++, at the metrics flush; counted on the web)
      mallocsAfterBoot: m[MetricsOffsets.MALLOCS_AFTER_BOOT],
      mallocBytesAfterBoot: m[MetricsOffsets.MALLOC_BYTES_AFTER_BOOT],

      // OSC In/Out metrics
      oscInMessagesReceived: m[MetricsOffsets.OSC_IN_MESSAGES_RECEIVED],
      oscInMessagesDropped: m[MetricsOffsets.OSC_IN_DROPPED_MESSAGES],
      oscInBytesReceived: m[MetricsOffsets.OSC_IN_BYTES_RECEIVED],
      debugMessagesReceived: m[MetricsOffsets.DEBUG_MESSAGES_RECEIVED],
      debugBytesReceived: m[MetricsOffsets.DEBUG_BYTES_RECEIVED],
      oscOutMessagesSent: m[MetricsOffsets.OSC_OUT_MESSAGES_SENT],
      oscOutBytesSent: m[MetricsOffsets.OSC_OUT_BYTES_SENT],

      // Error metrics
      engineWasmErrors: m[MetricsOffsets.ENGINE_WASM_ERRORS],
      oscInCorrupted: m[MetricsOffsets.OSC_IN_CORRUPTED],
      ringBufferDirectWriteFails: m[MetricsOffsets.RING_BUFFER_DIRECT_WRITE_FAILS],

      // System info (cross-platform; written by shared C++ at init)
      clockworkCommit: m[MetricsOffsets.CLOCKWORK_COMMIT],
      audioSampleRate: m[MetricsOffsets.AUDIO_SAMPLE_RATE],
      audioBlockSize: m[MetricsOffsets.AUDIO_BLOCK_SIZE],
      audioOutputChannels: m[MetricsOffsets.AUDIO_OUTPUT_CHANNELS],
      audioInputChannels: m[MetricsOffsets.AUDIO_INPUT_CHANNELS],

      // ClockworkClock readouts (cross-platform; written per block). Fixed-point:
      // tempo is milli-BPM (÷1000), beat/phase are ×100.
      clockTempoMbpm: m[MetricsOffsets.CLOCK_TEMPO_MBPM],
      clockBeatCenti: m[MetricsOffsets.CLOCK_BEAT_CENTI],
      clockPhaseCenti: m[MetricsOffsets.CLOCK_PHASE_CENTI],
      clockPlaying: m[MetricsOffsets.CLOCK_PLAYING],

      // Link + Link Audio (native-only; no web writer, so always 0 on WASM —
      // present here so getMetrics() keys are mode-independent).
      linkPeers: m[MetricsOffsets.LINK_PEERS],
      linkTempoMbpm: m[MetricsOffsets.LINK_TEMPO_MBPM],
      linkBeatCenti: m[MetricsOffsets.LINK_BEAT_CENTI],
      linkPhaseCenti: m[MetricsOffsets.LINK_PHASE_CENTI],
      linkPlaying: m[MetricsOffsets.LINK_PLAYING],
      linkAudioInChannels: m[MetricsOffsets.LINK_AUDIO_IN_CHANNELS],
      linkAudioStreamRate: m[MetricsOffsets.LINK_AUDIO_STREAM_RATE],
      linkAudioUnderruns: m[MetricsOffsets.LINK_AUDIO_UNDERRUNS],
      linkAudioBufferedMs: m[MetricsOffsets.LINK_AUDIO_BUFFERED_MS],
      linkAudioDriftPpm: m[MetricsOffsets.LINK_AUDIO_DRIFT_PPM],
      linkAudioPublish: m[MetricsOffsets.LINK_AUDIO_PUBLISH],
      linkAudioSinks: m[MetricsOffsets.LINK_AUDIO_SINKS],

      // Mode
      mode: this.#mode,
    };

    // Build buffer usage objects from raw metrics
    const bc = this.#bufferConstants;
    if (m[MetricsOffsets.IN_BUFFER_USED_BYTES] !== undefined && bc) {
      metrics.inBufferUsed = {
        bytes: m[MetricsOffsets.IN_BUFFER_USED_BYTES],
        percentage: (m[MetricsOffsets.IN_BUFFER_USED_BYTES] / bc.IN_RING_SIZE) * 100,
        peakBytes: m[MetricsOffsets.IN_BUFFER_PEAK_BYTES],
        peakPercentage: (m[MetricsOffsets.IN_BUFFER_PEAK_BYTES] / bc.IN_RING_SIZE) * 100,
        capacity: bc.IN_RING_SIZE,
      };
      metrics.outBufferUsed = {
        bytes: m[MetricsOffsets.OUT_BUFFER_USED_BYTES],
        percentage: (m[MetricsOffsets.OUT_BUFFER_USED_BYTES] / bc.RT_OUT_RING_SIZE) * 100,
        peakBytes: m[MetricsOffsets.OUT_BUFFER_PEAK_BYTES],
        peakPercentage: (m[MetricsOffsets.OUT_BUFFER_PEAK_BYTES] / bc.RT_OUT_RING_SIZE) * 100,
        capacity: bc.RT_OUT_RING_SIZE,
      };
      metrics.nrtOutBufferUsed = {
        bytes: m[MetricsOffsets.NRT_OUT_BUFFER_USED_BYTES],
        percentage: (m[MetricsOffsets.NRT_OUT_BUFFER_USED_BYTES] / bc.NRT_OUT_RING_SIZE) * 100,
        peakBytes: m[MetricsOffsets.NRT_OUT_BUFFER_PEAK_BYTES],
        peakPercentage: (m[MetricsOffsets.NRT_OUT_BUFFER_PEAK_BYTES] / bc.NRT_OUT_RING_SIZE) * 100,
        capacity: bc.NRT_OUT_RING_SIZE,
      };
    }

    // Context-provided metrics
    if (context.clockOffsetMs !== undefined) metrics.clockOffsetMs = context.clockOffsetMs;
    if (context.audioContextState) metrics.audioContextState = context.audioContextState;
    // Whatever the guest declared, read back out of the range it declared it
    // in. Clockwork names none of these.
    for (const [name, def] of Object.entries(this.#guestMetrics)) {
      metrics[name] = m[MetricsOffsets.GUEST_METRICS_BASE + def.slot];
    }

    // Audio diagnostics from merged array context slots
    metrics.audioHealthPct = context.audioHealthPct ?? 100;
    metrics.hasPlaybackStats = !!context.playbackStats;
    if (context.playbackStats) {
      metrics.glitchCount = context.playbackStats.fallbackFramesEvents ?? 0;
      metrics.glitchDurationMs = Math.round((context.playbackStats.fallbackFramesDuration ?? 0) * 1000);
      metrics.averageLatencyUs = Math.round((context.playbackStats.averageLatency ?? 0) * 1_000_000);
      metrics.maxLatencyUs = Math.round((context.playbackStats.maximumLatency ?? 0) * 1_000_000);
      metrics.totalFramesDurationMs = Math.round((context.playbackStats.totalFramesDuration ?? 0) * 1000);
    } else {
      metrics.glitchCount = 0;
      metrics.glitchDurationMs = 0;
      metrics.averageLatencyUs = 0;
      metrics.maxLatencyUs = 0;
      metrics.totalFramesDurationMs = 0;
    }

    if (this.#mode === 'postMessage' && context.transportMetrics) {
      Object.assign(metrics, context.transportMetrics);
    }

    return metrics;
  }

  /**
   * Update the merged array with current metrics from SAB/snapshot + context.
   * Zero-allocation: writes into the pre-allocated Uint32Array.
   * @param {Object} context - Context with additional metric sources
   */
  updateMergedArray(context = {}) {
    const arr = this.#mergedArray;
    let engineWords = null;   // the engine's metrics, with the guest's counters after clockwork's words

    // Copy slots 0-49 from SAB or snapshot
    if (this.#mode === 'postMessage') {
      if (this.#cachedSnapshotBuffer) {
        // every word of the struct the snapshot carries, the heap's census at 53-57 included
        const words = Math.min(MetricsOffsets.SAB_METRICS_WORDS, this.#cachedSnapshotBuffer.byteLength >> 2);
        const view = new Uint32Array(this.#cachedSnapshotBuffer, 0, words);
        arr.set(view);
        engineWords = new Uint32Array(this.#cachedSnapshotBuffer, 0, this.#cachedSnapshotBuffer.byteLength >> 2);
      }
      // PM mode: overlay transport metrics into the merged array
      if (context.transportMetrics) {
        if (context.transportMetrics.oscOutMessagesSent !== undefined) {
          arr[MetricsOffsets.OSC_OUT_MESSAGES_SENT] = context.transportMetrics.oscOutMessagesSent;
        }
        if (context.transportMetrics.oscOutBytesSent !== undefined) {
          arr[MetricsOffsets.OSC_OUT_BYTES_SENT] = context.transportMetrics.oscOutBytesSent;
        }
      }
    } else if (this.#metricsView) {
      // The words clockwork writes. The engine's block goes on with the guest's counters, which are merged below.
      for (let i = 0; i < MetricsOffsets.SAB_METRICS_WORDS; i++) arr[i] = this.#metricsView[i];
      engineWords = this.#metricsView;
    }

    // The page's own subsystems (MIDI, game controller input), which the
    // engine in the worklet cannot know about, beside the ones it wrote.
    arr[MetricsOffsets.SUBSYSTEMS] |= context.subsystems ?? 0;

    // Context slots 46+
    // clockOffsetMs is signed — stored as int32 via DataView
    const dv = this.#mergedDV;
    dv.setInt32(MetricsOffsets.CTX_CLOCK_OFFSET_MS * 4, context.clockOffsetMs ?? 0, true);

    // audioContextState enum: unknown=0, running=1, suspended=2, closed=3, interrupted=4
    const stateStr = context.audioContextState || 'unknown';
    const stateEnum = { unknown: 0, running: 1, suspended: 2, closed: 3, interrupted: 4 };
    arr[MetricsOffsets.CTX_AUDIO_CONTEXT_STATE] = stateEnum[stateStr] ?? 0;

    // The guest's numbers, by declared name into the declared slot. A number comes from the page's client
    // when it gives one for that name (what only the client knows: a pool it keeps in the page). Otherwise it is
    // the counter the guest set in the engine (DspHost::metric), which every reader on every target sees alike.
    // A value for a name that was never declared has nowhere to go and is dropped; a declared name that neither
    // gives reads zero.
    const guestValues = context.guestMetrics || {};
    for (const [name, def] of Object.entries(this.#guestMetrics)) {
      const v = guestValues[name];
      const counter = engineWords?.[MetricsOffsets.ENGINE_GUEST_METRICS_BASE + def.slot];
      arr[MetricsOffsets.GUEST_METRICS_BASE + def.slot] = Number.isFinite(v) ? v : (counter ?? 0);
    }


    // Static capacities from bufferConstants
    const bc = this.#bufferConstants;
    arr[MetricsOffsets.CTX_IN_BUFFER_CAPACITY] = bc?.IN_RING_SIZE ?? 0;
    arr[MetricsOffsets.CTX_OUT_BUFFER_CAPACITY] = bc?.RT_OUT_RING_SIZE ?? 0;
    arr[MetricsOffsets.CTX_NRT_OUT_BUFFER_CAPACITY] = bc?.NRT_OUT_RING_SIZE ?? 0;

    // Mode enum: 0=sab, 1=postMessage
    arr[MetricsOffsets.CTX_MODE] = this.#mode === 'sab' ? 0 : 1;

    // Audio diagnostics [68-74]
    arr[MetricsOffsets.CTX_HAS_PLAYBACK_STATS] = context.playbackStats ? 1 : 0;
    if (context.playbackStats) {
      arr[MetricsOffsets.CTX_GLITCH_COUNT] = context.playbackStats.fallbackFramesEvents ?? 0;
      arr[MetricsOffsets.CTX_GLITCH_DURATION_MS] = Math.round((context.playbackStats.fallbackFramesDuration ?? 0) * 1000);
      arr[MetricsOffsets.CTX_AVERAGE_LATENCY_US] = Math.round((context.playbackStats.averageLatency ?? 0) * 1_000_000);
      arr[MetricsOffsets.CTX_MAX_LATENCY_US] = Math.round((context.playbackStats.maximumLatency ?? 0) * 1_000_000);
      arr[MetricsOffsets.CTX_TOTAL_FRAMES_DURATION_MS] = Math.round((context.playbackStats.totalFramesDuration ?? 0) * 1000);
    }
    arr[MetricsOffsets.CTX_AUDIO_HEALTH_PCT] = context.audioHealthPct ?? 100;
  }

  /**
   * Get the merged array reference (same Uint32Array every call — zero allocation).
   * Call updateMergedArray() first to refresh values.
   * @returns {Uint32Array}
   */
  getMergedArray() {
    return this.#mergedArray;
  }

  /**
   * Get buffer constants
   * @returns {Object|null}
   */
  get bufferConstants() {
    return this.#bufferConstants;
  }

  /**
   * Get ring buffer base address
   * @returns {number}
   */
  get arenaBase() {
    return this.#arenaBase;
  }

  /**
   * Get shared buffer
   * @returns {SharedArrayBuffer|null}
   */
  get sharedBuffer() {
    return this.#sharedBuffer;
  }
}
