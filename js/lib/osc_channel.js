// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron

import { engineRings, ringMaxMessage, ringWrite } from './ring.js';
import * as MetricsOffsets from './metrics_offsets.js';
import { calculateInControlIndices } from './ring_cursor_offsets.js';
import { generationView, hasInstance } from './arena.js';
import { sampleClockReader } from './sample_clock.js';
import { answersWithoutGuest, REASON_NO_INSTANCE, REASON_RING_FULL, REASON_TOO_BIG } from './clockwork_sys.js';

// What a refused send says (`lastRefusal`): the words are clockwork_sys.js's, as the C's are clockwork_sys.h's.
export { REASON_RING_FULL, REASON_TOO_BIG };

// postMessage mode: how far past the audio thread's last word on the time the channel will count by the wall clock.
// It says so every few blocks while it renders (the worklet's CLOCK_POST_BLOCKS); past this without a word, it has
// stopped (suspended, interrupted, reloading), and so does the clock.
const CLOCK_HEARD_FOR_SECS = 0.1;

/**
 * OscChannel - sends OSC to the audio worklet.
 *
 * A dumb transport: it frames the OSC bytes onto the IN ring (SAB mode) or
 * postMessages them to the worklet (postMessage mode). All classification and
 * scheduling happens on the audio thread (the engine's OscIngress + scheduler);
 * the producer never classifies.
 *
 * In SAB mode the channel frames the message onto the ingress ring itself,
 * with js/lib/ring.js: the ring code of clockwork_client_send, restated, and
 * held to it by test/ring_cross.test.mjs. Nothing compiled runs on the
 * channel's thread, so it needs nothing of the engine's but the memory the
 * rings are in (docs/THREADS.md).
 *
 * Works in both SAB and postMessage modes. Can be transferred to Web Workers
 * for direct communication with the AudioWorklet. A worker holding a channel
 * is a thread of the page, and the page is the engine's one client
 * (src/clockwork_client.h, ONE CLIENT): in SAB mode a worker terminated
 * mid-send leaves the IN ring locked for good, so close its channel first.
 */
export class OscChannel {
    #mode;
    #directPort;         // postMessage mode: MessagePort to worklet
    #sabConfig;          // SAB mode: { sharedBuffer, arenaBase, bufferConstants, controlIndices }
    #ingress;            // SAB mode: the engine's ingress ring (js/lib/ring.js)
    #metricsView;        // SAB mode: Int32Array view into metrics region
    #generationView;     // SAB mode: the arena's generation word, read before a write (odd: no instance)
    #sourceId;           // Numeric source ID (0 = main thread, 1+ = workers)
    #lastRefusal = null; // why the last send was refused, or null when it was written
    #onRefused = null;   // (bytes, reason) => void: the owner's ear for a refusal

    // Node ID allocation (range-based)
    #nodeIdView;         // SAB mode: Int32Array view for atomic counter
    #nodeIdFrom;         // Start of current range (inclusive)
    #nodeIdTo;           // End of current range (exclusive)
    #nextNodeId;         // Next ID to return within range
    #nodeIdRangeSize;    // Number of IDs per range allocation
    #nodeIdSource;       // PM mode (main thread): function to claim a range directly
    #nodeIdPort;         // PM mode (worker): MessagePort for requesting ranges from main thread
    #pendingNodeIdRange; // PM mode (worker): pre-fetched next range
    #transferNodeIdPort; // PM mode: port to include in transferList (created by transferable getter)

    // The engine's clock (now)
    #readClock = null;   // SAB mode: the sample clock in the arena
    #clockReading = {};  // SAB mode: what #readClock fills, each time
    #heardClock = null;  // PM mode: { ntp, at } — the audio thread's last word on the time, and when it came (ms)
    #lastNow = 0;        // the last reading given: a reading never goes back

    // Local metrics counters
    // SAB mode: used for tracking, then written atomically to shared memory
    // PM mode: accumulated locally, reported via getMetrics()
    #localMetrics = {
        messagesSent: 0,
        bytesSent: 0,
    };

    /**
     * Private constructor - use static factory methods
     */
    constructor(mode, config) {
        this.#mode = mode;
        this.#sourceId = config.sourceId ?? 0;
        this.#nodeIdRangeSize = 1000;

        if (mode === 'postMessage') {
            this.#directPort = config.port;
            // the audio thread's word on the time, down this port while it renders (now)
            if (this.#directPort) {
                this.#directPort.onmessage = ({ data }) => {
                    if (data?.type === 'clock') this.#heardClock = { ntp: data.ntp, at: performance.now() };
                };
            }
        } else {
            this.#sabConfig = {
                sharedBuffer: config.sharedBuffer,
                arenaBase: config.arenaBase,
                bufferConstants: config.bufferConstants,
                controlIndices: config.controlIndices,
            };
            // The transport hands its own; a channel rebuilt in a worker finds
            // the ring from the table, as everything else here does.
            this.#ingress = config.ingress ?? (config.sharedBuffer && config.bufferConstants
                ? engineRings(config.sharedBuffer, config.arenaBase, config.bufferConstants).ingress
                : null);

            // Create metrics view at correct offset within SharedArrayBuffer
            if (config.sharedBuffer && config.bufferConstants) {
                const metricsBase = config.arenaBase + config.bufferConstants.METRICS_START;
                this.#metricsView = new Int32Array(
                    config.sharedBuffer,
                    metricsBase,
                    config.bufferConstants.METRICS_SIZE / 4
                );
                // The boundary's word on whether there is a guest to write
                // to: the generation word, which every door reads
                // (docs/RESTARTS.md, rule 1).
                this.#generationView = generationView(config.sharedBuffer, config.arenaBase);
            }

            if (config.sharedBuffer && config.bufferConstants?.SAMPLE_CLOCK_START !== undefined) {
                this.#readClock = sampleClockReader(config.sharedBuffer, config.arenaBase + config.bufferConstants.SAMPLE_CLOCK_START);
            }

            // Create node ID counter view for atomic range allocation
            if (config.sharedBuffer && config.bufferConstants?.NODE_ID_COUNTER_START !== undefined) {
                const counterBase = config.arenaBase + config.bufferConstants.NODE_ID_COUNTER_START;
                this.#nodeIdView = new Int32Array(config.sharedBuffer, counterBase, 1);
                this.#claimNodeIdRange();
            }
        }

        // PM mode: accept a direct range source function (main thread)
        if (config.nodeIdSource) {
            this.#nodeIdSource = config.nodeIdSource;
            this.#claimNodeIdRange();
        }

        // Accept a pre-assigned range (for PM worker channels via fromTransferable)
        if (config.nodeIdRange) {
            this.#nodeIdFrom = config.nodeIdRange.from;
            this.#nodeIdTo = config.nodeIdRange.to;
            this.#nextNodeId = config.nodeIdRange.from;
        }

        // PM mode (worker): MessagePort for requesting more ranges from main thread
        if (config.nodeIdPort) {
            this.#nodeIdPort = config.nodeIdPort;
            this.#nodeIdPort.onmessage = (e) => {
                if (e.data.type === 'nodeIdRange') {
                    this.#pendingNodeIdRange = { from: e.data.from, to: e.data.to };
                }
            };
            // Pre-request the first extra range
            this.#requestNodeIdRange();
        }
    }

    // =========================================================================
    // Metrics
    // =========================================================================

    /**
     * Record a successful send — message + byte counts.
     * @param {number} byteCount - Size of the message in bytes
     */
    #recordSend(byteCount) {
        if (this.#mode === 'sab' && this.#metricsView) {
            Atomics.add(this.#metricsView, MetricsOffsets.OSC_OUT_MESSAGES_SENT, 1);
            Atomics.add(this.#metricsView, MetricsOffsets.OSC_OUT_BYTES_SENT, byteCount);
        } else {
            this.#localMetrics.messagesSent++;
            this.#localMetrics.bytesSent += byteCount;
        }
    }

    /**
     * Get and reset local metrics (for periodic reporting)
     * @returns {Object} Metrics snapshot
     */
    getAndResetMetrics() {
        const snapshot = { ...this.#localMetrics };
        this.#localMetrics = { messagesSent: 0, bytesSent: 0 };
        return snapshot;
    }

    /**
     * Get current metrics snapshot.
     * SAB mode: reads aggregated metrics from shared memory
     * PM mode: returns local metrics (aggregated via heartbeat)
     */
    getMetrics() {
        if (this.#mode === 'sab' && this.#metricsView) {
            return {
                messagesSent: Atomics.load(this.#metricsView, MetricsOffsets.OSC_OUT_MESSAGES_SENT),
                bytesSent: Atomics.load(this.#metricsView, MetricsOffsets.OSC_OUT_BYTES_SENT),
            };
        }
        return { ...this.#localMetrics };
    }

    // =========================================================================
    // Sending
    // =========================================================================

    /**
     * Send an OSC message: frame it onto the IN ring (SAB) or postMessage it to
     * the worklet (PM). Classification and scheduling happen on the audio thread
     * (the engine's OscIngress + BundleScheduler) — the producer never classifies.
     *
     * In SAB mode a send is refused for two reasons, and `lastRefusal` says
     * which. The ring was FULL (REASON_RING_FULL): transient, because
     * producers take turns on the ring's write lock, waiting rather than
     * giving up, so contention between a worker and the main thread costs a
     * moment instead of a dropped message, and a ring that is really full
     * drains next block. Or there is NO INSTANCE (REASON_NO_INSTANCE): the
     * engine is between guests, nothing was written, and the message is sent
     * again after /clockwork/setup; a message under /clockwork/ is never
     * refused for this (docs/RESTARTS.md). The boundary reports this to the
     * sender, as clockwork_client_send reports it to its caller: the owner
     * is also called through `onRefused`, with the bytes.
     *
     * @param {Uint8Array} oscData - OSC message bytes
     * @returns {boolean} true if sent
     */
    send(oscData) {
        if (this.#mode === 'postMessage') {
            if (!this.#directPort) return false;
            this.#directPort.postMessage({ type: 'osc', oscData, sourceId: this.#sourceId });
            this.#recordSend(oscData.length);
            this.#lastRefusal = null;
            return true;
        }

        if (!this.#ingress) return false;

        const bytes = oscData instanceof Uint8Array ? oscData : new Uint8Array(oscData);
        if (bytes.length === 0) return false;
        if (this.#generationView
            && !hasInstance(Atomics.load(this.#generationView, 0))
            && !answersWithoutGuest(bytes)) {
            return this.#refuse(bytes, REASON_NO_INSTANCE);
        }
        // Larger than the ring always takes: refused now rather than as full for good (ring.js ringMaxMessage).
        if (bytes.length > ringMaxMessage(this.#ingress.bytes.length)) return this.#refuse(bytes, REASON_TOO_BIG);
        const success = ringWrite(this.#ingress, bytes, this.#sourceId);
        if (success) {
            this.#recordSend(oscData.length);
            this.#lastRefusal = null;
            return true;
        }
        if (this.#metricsView) {
            // The ring had no room; counted.
            Atomics.add(this.#metricsView, MetricsOffsets.RING_BUFFER_DIRECT_WRITE_FAILS, 1);
        }
        return this.#refuse(bytes, REASON_RING_FULL);
    }

    #refuse(bytes, reason) {
        this.#lastRefusal = reason;
        if (this.#onRefused) this.#onRefused(bytes, reason);
        return false;
    }

    /** Why the last send was refused (REASON_NO_INSTANCE, REASON_RING_FULL, REASON_TOO_BIG), or null when it was written. */
    get lastRefusal() { return this.#lastRefusal; }

    /** The owner's refusal callback: called with the bytes that were not
     *  written and the reason, in the call to send() that refused them. */
    set onRefused(fn) { this.#onRefused = typeof fn === 'function' ? fn : null; }
    get onRefused() { return this.#onRefused; }

    // =========================================================================
    // The engine's clock
    // =========================================================================

    /**
     * The engine's clock, in NTP seconds: the time its audio thread has reached, readable on any thread the channel
     * is on — a worker cannot see the AudioContext, and a time the page posts it goes stale. The clock bundles are
     * stamped on (Clockwork#clock's now()), taken from the audio thread itself, once a block: it stands still while
     * the audio does (suspended, interrupted), and after a reload it is the new engine's from its first block. 0 until
     * the engine has rendered one.
     *
     * SAB mode reads the sample clock the audio thread publishes into the arena. postMessage mode hears it from the
     * audio thread every few blocks, and counts on from the last word by the wall clock, no further than
     * CLOCK_HEARD_FOR_SECS: an engine that has gone quiet has stopped.
     *
     * @returns {number} NTP seconds, or 0
     */
    now() {
        let t;
        if (this.#readClock) t = this.#readClock(this.#clockReading)?.renderNtp ?? 0;
        else {
            const heard = this.#heardClock;
            if (!heard) return 0;
            // Carried on by the page's clock from the last word, which the
            // next word can land behind: the reading holds, never back.
            t = heard.ntp + Math.min(CLOCK_HEARD_FOR_SECS, Math.max(0, (performance.now() - heard.at) / 1000));
        }
        if (t < this.#lastNow) return this.#lastNow;
        this.#lastNow = t;
        return t;
    }

    /**
     * The engine's time as a reply carried it: the start of the block the engine wrote the reply in. The page gives
     * it here before it hands the reply over, so now(), read as the reply arrives, is never before the reply's time.
     *
     * postMessage mode: a time past the reading is the audio thread's latest word, as a clock message is. The audio
     * thread renders blocks faster than the page's clock runs while it catches up after a late callback, and a
     * clock message comes once in several blocks, so a reply can be written in a block past the last word carried
     * on. Before the first clock message it starts no clock. SAB mode reads the engine's own clock, which is at or
     * past every reply's block: nothing to do.
     *
     * @param {number} ntp - NTP seconds
     */
    replyTime(ntp) {
        if (this.#readClock || !this.#heardClock) return;
        if (ntp > this.now()) this.#heardClock = { ntp, at: performance.now() };
    }

    // =========================================================================
    // Node ID Allocation
    // =========================================================================

    /**
     * Get the next unique node ID.
     *
     * SAB mode: single atomic increment — always correct, no batching needed.
     * PM mode: range-based allocation with async pre-fetching from main thread.
     *
     * @returns {number} A unique node ID (>= 1000)
     */
    nextNodeId() {
        // SAB mode: direct atomic increment, no ranges
        if (this.#nodeIdView) {
            return Atomics.add(this.#nodeIdView, 0, 1);
        }

        // PM mode: range-based allocation
        if (this.#nextNodeId >= this.#nodeIdTo) {
            this.#claimNodeIdRange();
        }
        const id = this.#nextNodeId++;
        // Pre-request next range at halfway through current range (PM worker only)
        if (this.#nodeIdPort && !this.#pendingNodeIdRange &&
            (this.#nodeIdTo - this.#nextNodeId) <= (this.#nodeIdRangeSize >>> 1)) {
            this.#requestNodeIdRange();
        }
        return id;
    }

    /**
     * Claim a new range of node IDs (PM mode only).
     * Main thread: use the direct source function.
     * Worker: use pre-fetched range from main thread.
     */
    #claimNodeIdRange() {
        if (this.#nodeIdSource) {
            // PM mode (main thread): direct range allocation
            const range = this.#nodeIdSource(this.#nodeIdRangeSize);
            this.#nodeIdFrom = range.from;
            this.#nodeIdTo = range.to;
            this.#nextNodeId = range.from;
        } else if (this.#pendingNodeIdRange) {
            // PM mode (worker): use pre-fetched range
            this.#nodeIdFrom = this.#pendingNodeIdRange.from;
            this.#nodeIdTo = this.#pendingNodeIdRange.to;
            this.#nextNodeId = this.#pendingNodeIdRange.from;
            this.#pendingNodeIdRange = null;
            // Pre-request the next range
            this.#requestNodeIdRange();
        } else if (this.#nodeIdPort) {
            // PM mode (worker): pre-fetched range hasn't arrived yet.
            // This only happens if IDs are consumed faster than the postMessage
            // round-trip — i.e. a tight synchronous loop of >9000 IDs without
            // yielding to the event loop.
            throw new Error(
                '[OscChannel] Node ID range exhausted before async refill arrived. ' +
                'Yield to the event loop between large batches of nextNodeId() calls.'
            );
        }
    }

    /**
     * Request a new node ID range from the main thread via MessagePort.
     * Used by PM mode worker channels.
     */
    #requestNodeIdRange() {
        if (this.#nodeIdPort) {
            this.#nodeIdPort.postMessage({ type: 'requestNodeIdRange' });
        }
    }

    // =========================================================================
    // Properties
    // =========================================================================

    /**
     * Get the transport mode
     * @returns {'sab' | 'postMessage'}
     */
    get mode() {
        return this.#mode;
    }

    /**
     * Get data needed to transfer this channel to a worker
     * Use with: worker.postMessage({ channel: oscChannel.transferable }, oscChannel.transferList)
     * @returns {Object} Serializable config object
     */
    get transferable() {
        const base = {
            mode: this.#mode,
            sourceId: this.#sourceId,
        };

        if (this.#mode === 'postMessage') {
            // Claim a large initial range for the worker channel.
            // PM workers can't claim ranges synchronously (no SAB),
            // so we give them a generous initial allocation.
            // They can request more async via nodeIdPort.
            const workerRangeSize = this.#nodeIdRangeSize * 10;
            let nodeIdRange;
            let nodeIdPort;
            if (this.#nodeIdSource) {
                const range = this.#nodeIdSource(workerRangeSize);
                nodeIdRange = { from: range.from, to: range.to };

                // Create a MessageChannel for the worker to request more ranges
                const nodeIdChannel = new MessageChannel();
                const source = this.#nodeIdSource;
                const rangeSize = this.#nodeIdRangeSize;
                nodeIdChannel.port1.onmessage = (e) => {
                    if (e.data.type === 'requestNodeIdRange') {
                        const r = source(rangeSize);
                        nodeIdChannel.port1.postMessage({ type: 'nodeIdRange', from: r.from, to: r.to });
                    }
                };
                nodeIdPort = nodeIdChannel.port2;
                this.#transferNodeIdPort = nodeIdPort;
            }
            return {
                ...base,
                port: this.#directPort,
                nodeIdRange,
                nodeIdPort,
            };
        } else {
            return {
                ...base,
                sharedBuffer: this.#sabConfig.sharedBuffer,
                arenaBase: this.#sabConfig.arenaBase,
                bufferConstants: this.#sabConfig.bufferConstants,
                controlIndices: this.#sabConfig.controlIndices,
            };
        }
    }

    /**
     * Get the list of transferable objects for postMessage
     * @returns {Array} Array of transferable objects
     */
    get transferList() {
        const list = [];
        if (this.#mode === 'postMessage' && this.#directPort) {
            list.push(this.#directPort);
        }
        if (this.#transferNodeIdPort) {
            list.push(this.#transferNodeIdPort);
            this.#transferNodeIdPort = null;
        }
        return list;
    }

    /**
     * Close the channel
     */
    close() {
        if (this.#mode === 'postMessage' && this.#directPort) {
            this.#directPort.close();
            this.#directPort = null;
        }
        this.#ingress = null;
    }

    // =========================================================================
    // Static Factory Methods
    // =========================================================================

    /**
     * Create a postMessage-backed OscChannel
     * @private
     * @param {Object} config
     * @param {MessagePort} config.port - MessagePort connected to the worklet
     * @param {number} [config.sourceId=0] - Source ID (0 = main, 1+ = workers)
     * @returns {OscChannel}
     */
    static createPostMessage(config) {
        return new OscChannel('postMessage', config);
    }

    /**
     * Create a SAB-backed OscChannel
     * @private
     * @param {Object} config
     * @param {SharedArrayBuffer} config.sharedBuffer
     * @param {number} config.arenaBase
     * @param {Object} config.bufferConstants
     * @param {Object} [config.controlIndices] - If not provided, will be calculated
     * @param {number} [config.sourceId=0] - Source ID (0 = main, 1+ = workers)
     * @returns {OscChannel}
     */
    static createSAB(config) {
        // Calculate control indices if not provided
        let controlIndices = config.controlIndices;
        if (!controlIndices) {
            controlIndices = calculateInControlIndices(
                config.arenaBase,
                config.bufferConstants.RING_CURSORS_START
            );
        }

        return new OscChannel('sab', {
            sharedBuffer: config.sharedBuffer,
            arenaBase: config.arenaBase,
            bufferConstants: config.bufferConstants,
            controlIndices,
            ingress: config.ingress,
            sourceId: config.sourceId,
        });
    }

    /**
     * Reconstruct an OscChannel from transferred data.
     * Use in worker: const channel = await OscChannel.fromTransferable(event.data.channel)
     *
     * @param {Object} data - Data from transferable getter
     * @returns {Promise<OscChannel>}
     */
    static async fromTransferable(data) {
        if (data.mode === 'postMessage') {
            return new OscChannel('postMessage', {
                port: data.port,
                sourceId: data.sourceId,
                nodeIdRange: data.nodeIdRange,
                nodeIdPort: data.nodeIdPort,
            });
        } else {
            return new OscChannel('sab', {
                sharedBuffer: data.sharedBuffer,
                arenaBase: data.arenaBase,
                bufferConstants: data.bufferConstants,
                controlIndices: data.controlIndices,
                sourceId: data.sourceId,
            });
        }
    }
}
