import type { BridgeNotice, Frame, Hello, LedgerEntry, StationFrame, SyncResult } from '../types/telemetry';

/** 6 s at 100 Hz. */
export const RING_SAMPLES = 600;
export const LEDGER_KEEP = 512;
export const REJECT_HOLD_MS = 8000;

export interface StationRing {
  data: Float32Array;
  /** Absolute index of the next sample to be written (= samples seen since the scenario started). */
  next: number;
  /** Absolute index where the current continuous trace began (-1 before the first frame). */
  origin: number;
  /** Number of valid samples currently in the ring (<= RING_SAMPLES). */
  filled: number;
  /** Samples that were missing (target gap) are stored as NaN so the trace shows a break, not a lie. */
  gaps: number;
}

function newRing(): StationRing {
  return { data: new Float32Array(RING_SAMPLES).fill(NaN), next: 0, origin: -1, filled: 0, gaps: 0 };
}

export interface Continuity {
  /** Times a latched alert tier/id went DOWN within one run (never legitimate). */
  lost: number;
  /** Times the dispatch counter exceeded the number of alerts (would be a double fire). */
  doubleFire: number;
  /** Process restarts observed by this page (supervisor_restarts delta). */
  restartsSeen: number;
}

export type Listener = () => void;

/**
 * Mutable, framework-free telemetry store. Waveform rings live here (not in React state) so the
 * canvases can read them at 60 fps without allocating or re-rendering. React components get a
 * throttled "version" tick via subscribe().
 */
export class TelemetryStore {
  hello: Hello | null = null;
  frame: Frame | null = null;
  prev: Frame | null = null;
  rings: StationRing[] = [];
  session = 0;
  framesIn = 0;
  replayedIn = 0;
  continuity: Continuity = { lost: 0, doubleFire: 0, restartsSeen: 0 };
  /** station id -> performance.now() deadline until which the "noise rejected" badge shows */
  rejectedUntil = new Map<string, number>();
  noiseRejectedUntil = 0;
  lastSync: SyncResult | null = null;
  ledger = new Map<number, LedgerEntry>();
  /** Estimated sim-seconds per wall-second (1 at real time, >1 when the target is accelerated). */
  simRate = 1;
  frameWall = 0;
  /** After a restart the alert section clears a tick later than the clock: ignore regressions until this sim time. */
  private graceUntilSim = 0;

  private listeners = new Set<Listener>();
  private pendingWall = 0;

  subscribe(fn: Listener): () => void {
    this.listeners.add(fn);
    return () => this.listeners.delete(fn);
  }

  emit(): void {
    for (const l of this.listeners) l();
  }

  private ensureRings(n: number): void {
    while (this.rings.length < n) this.rings.push(newRing());
  }

  resetWaveforms(): void {
    for (let i = 0; i < this.rings.length; i++) this.rings[i] = newRing();
  }

  ingestHello(h: Hello): void {
    this.hello = h;
    this.ensureRings(h.stations.length);
    this.mergeLedger(h.ledger?.entries ?? []);
  }

  mergeLedger(entries: LedgerEntry[]): void {
    for (const e of entries) {
      const old = this.ledger.get(e.seq_no);
      if (old && old.hash !== e.hash) {
        // The target's vault was recreated: an old chain and a new one must never be spliced.
        this.ledger.clear();
        break;
      }
    }
    for (const e of entries) this.ledger.set(e.seq_no, e);
    // Keep only the newest unbroken run. If this tab missed entries (a snapshot from page load,
    // then a later tail), the older run cannot be chained to the newer one, and a hole must not
    // read as tampering when the proof is recomputed.
    const seqs = [...this.ledger.keys()].sort((a, b) => a - b);
    let runStart = 0;
    for (let i = 1; i < seqs.length; i++) if (seqs[i] !== (seqs[i - 1] ?? 0) + 1) runStart = i;
    for (const k of seqs.slice(0, runStart)) this.ledger.delete(k);
    if (this.ledger.size > LEDGER_KEEP) {
      const keys = [...this.ledger.keys()].sort((a, b) => a - b);
      for (const k of keys.slice(0, keys.length - LEDGER_KEEP)) this.ledger.delete(k);
    }
  }

  ledgerEntries(): LedgerEntry[] {
    return [...this.ledger.values()].sort((a, b) => a.seq_no - b.seq_no);
  }

  private pushSamples(ring: StationRing, sf: StationFrame): void {
    const fi = sf.first_index;
    if (ring.origin < 0) {
      ring.origin = fi; // first frame ever (may itself be a flagged catch-up)
    } else if (sf.restart || fi < ring.next) {
      // sample counter went backwards: scenario restart or replay loop. Start a clean trace.
      ring.data.fill(NaN);
      ring.origin = fi;
    } else if (fi > ring.next) {
      // Missing samples (frame loss / target gap): NaN makes the trace visibly broken, not interpolated.
      const missing = Math.min(fi - ring.next, RING_SAMPLES);
      for (let i = 0; i < missing; i++) ring.data[(ring.next + i) % RING_SAMPLES] = NaN;
      ring.gaps += 1;
    }
    for (let i = 0; i < sf.samples.length; i++) {
      ring.data[(fi + i) % RING_SAMPLES] = sf.samples[i] ?? NaN;
    }
    ring.next = fi + sf.samples.length;
    ring.filled = Math.min(RING_SAMPLES, ring.next - ring.origin);
  }

  ingestFrame(f: Frame, wallMs: number): void {
    const prev = this.frame;
    this.ensureRings(f.stations.length);

    const timeWentBack = prev !== null && f.sim_time_s < prev.sim_time_s - 0.5;
    const restarted = f.stations.some((s) => s.restart);
    const newSession = prev === null || timeWentBack || restarted || f.scenario_id !== prev.scenario_id;
    if (newSession) {
      this.session += 1;
      this.graceUntilSim = f.sim_time_s + 1.0;
      this.rejectedUntil.clear();
      this.noiseRejectedUntil = 0;
      if (prev !== null) this.resetWaveforms();
    }
    const sameRun = prev !== null && !newSession;

    f.stations.forEach((sf, i) => {
      const ring = this.rings[i];
      if (ring) this.pushSamples(ring, sf);
    });

    if (sameRun && prev) {
      // Latch continuity, judged only inside one run (a scenario change or reset legitimately clears it).
      const inGrace = f.sim_time_s < this.graceUntilSim;
      if (!inGrace && (f.alert.tier < prev.alert.tier || f.alert.alert_id < prev.alert.alert_id)) this.continuity.lost += 1;
      if (f.alert.dispatch_count > f.alert.alert_id) this.continuity.doubleFire += 1;
      if (f.stats.supervisor_restarts > prev.stats.supervisor_restarts) {
        this.continuity.restartsSeen += f.stats.supervisor_restarts - prev.stats.supervisor_restarts;
      }
      if (f.alert.false_alarm_rejections > prev.alert.false_alarm_rejections) {
        this.noiseRejectedUntil = wallMs + REJECT_HOLD_MS;
        for (const e of f.ledger_tail.entries) {
          if (e.event === 'NOISE_REJECTED') {
            const m = /NP-[A-Z]{3}/.exec(e.summary);
            if (m) this.rejectedUntil.set(m[0], wallMs + REJECT_HOLD_MS);
          }
        }
      }
      // sim-rate estimate for between-frame extrapolation (never extrapolates past ~120 ms)
      const dWall = (wallMs - this.frameWall) / 1000;
      const dSim = f.sim_time_s - prev.sim_time_s;
      if (dWall > 0.01 && dSim >= 0 && !f.replayed) {
        const inst = dSim / dWall;
        if (inst < 20) this.simRate = this.simRate * 0.8 + inst * 0.2;
      }
    }

    this.mergeLedger(f.ledger_tail.entries);
    this.prev = prev;
    this.frame = f;
    this.frameWall = wallMs;
    this.framesIn += 1;
    if (f.replayed) this.replayedIn += 1;
  }

  onNotice(n: BridgeNotice): void {
    if (n.event === 'sync' && n.phase === 'end') {
      const { replayed, dropped_by_ring_overflow, missing_in_sequence, first_seq, last_seq, duration_ms } = n;
      this.lastSync = { replayed, dropped_by_ring_overflow, missing_in_sequence, first_seq, last_seq, duration_ms };
    }
  }

  /** Scenario clock at wall time `wallMs`, extrapolated by at most 120 ms from the last frame. */
  simTimeAt(wallMs: number): number {
    const f = this.frame;
    if (!f) return 0;
    const dt = Math.min(0.12, Math.max(0, (wallMs - this.frameWall) / 1000));
    return f.sim_time_s + dt * (f.replayed ? 0 : this.simRate);
  }

  /** Samples oldest->newest for station i. Returns the absolute index of out[0] (or -1 if empty). */
  readRing(i: number, out: Float32Array): { startIndex: number; length: number } {
    const ring = this.rings[i];
    if (!ring || ring.origin < 0 || ring.filled === 0) return { startIndex: -1, length: 0 };
    const length = ring.filled; // only samples this client actually received since the trace began
    const start = ring.next - length;
    for (let k = 0; k < length; k++) out[k] = ring.data[(start + k) % RING_SAMPLES] ?? NaN;
    return { startIndex: start, length };
  }

  requestEmit(wallMs: number, minGapMs = 90): void {
    if (wallMs - this.pendingWall >= minGapMs) {
      this.pendingWall = wallMs;
      this.emit();
    }
  }
}
