import { createHash } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { gunzipSync } from 'node:zlib';
import { resolve } from 'node:path';
import { describe, expect, it } from 'vitest';
import type { Frame, Hello, LedgerEntry, StationFrame } from '../types/telemetry';
import { RING_SAMPLES, TelemetryStore } from './store';
import { entryHash, verifyChain } from './ledger';
import { surfaceRadiusKm, haversineKm } from './geo';

const CAPTURE = resolve(__dirname, '../../../evidence/gorkha_host_capture.jsonl.gz');

function loadCapture(): { hello: Hello; frames: Frame[] } {
  const lines = gunzipSync(readFileSync(CAPTURE)).toString('utf8').split('\n').filter(Boolean);
  const msgs = lines.map((l) => JSON.parse(l) as { type: string });
  return {
    hello: msgs.find((m) => m.type === 'hello') as Hello,
    frames: msgs.filter((m) => m.type === 'frame') as Frame[],
  };
}

function station(id: string, first: number, n: number, extra: Partial<StationFrame> = {}): StationFrame {
  return {
    id, first_index: first, restart: false, gap: false,
    samples: Array.from({ length: n }, (_, i) => first + i), filtered_g: 0, sta_lta: 1,
    triggered: false, trigger_time_s: 0, peak_g: 0, pd_cm: 0, tau_c_s: 0, ...extra,
  };
}

function frame(seq: number, sim: number, st: StationFrame[], over: Partial<Frame> = {}): Frame {
  return {
    type: 'frame', runtime: 'host-posix-sim', seq, ts_ns: seq * 5e7, scenario: 'gorkha_2015', scenario_id: 0,
    sim_time_s: sim, frame_idx: seq, best_effort_mode: false, storm_active: false, storm_mode: 'off', fault: 'none',
    alert: {
      tier: 0, tier_name: 'NOMINAL', quorum_count: 0, latched: false, alert_id: 0, dispatch_count: 0,
      false_alarm_rejections: 0, facilities: [],
      epicenter: { valid: false, lat: 0, lon: 0, origin_time_s: 0, est_mw: 0, residual_km: 0 },
    },
    stations: st,
    stats: {
      detect_to_quorum: { count: 0, p50_us: 0, p95_us: 0, p99_us: 0, max_us: 0, deadline_misses: 0 },
      sample_to_detect: { count: 0, p50_us: 0, p95_us: 0, p99_us: 0, max_us: 0, deadline_misses: 0 },
      supervisor_restarts: 0, last_restart_ms: 0,
    },
    ledger_tail: { total: 0, chain_ok: true, entries: [] }, ...over,
  };
}

describe('waveform rings', () => {
  it('assembles a seamless trace from consecutive frames', () => {
    const s = new TelemetryStore();
    for (let f = 0; f < 10; f++) s.ingestFrame(frame(f, f * 0.05, [station('A', f * 5, 5)]), f * 50);
    const out = new Float32Array(RING_SAMPLES);
    const r = s.readRing(0, out);
    expect(r).toEqual({ startIndex: 0, length: 50 });
    expect(Array.from(out.slice(0, 50))).toEqual(Array.from({ length: 50 }, (_, i) => i));
  });

  it('wraps at 600 samples and keeps absolute indices', () => {
    const s = new TelemetryStore();
    for (let f = 0; f < 200; f++) s.ingestFrame(frame(f, f * 0.05, [station('A', f * 5, 5)]), f * 50);
    const out = new Float32Array(RING_SAMPLES);
    const r = s.readRing(0, out);
    expect(r.length).toBe(600);
    expect(r.startIndex).toBe(400);
    expect(out[0]).toBe(400);
    expect(out[599]).toBe(999);
  });

  it('shows missing samples as NaN instead of interpolating', () => {
    const s = new TelemetryStore();
    s.ingestFrame(frame(0, 0, [station('A', 0, 5)]), 0);
    s.ingestFrame(frame(1, 0.1, [station('A', 10, 5, { gap: true })]), 50);
    const out = new Float32Array(RING_SAMPLES);
    s.readRing(0, out);
    expect(Array.from(out.slice(5, 10)).every(Number.isNaN)).toBe(true);
    expect(out[10]).toBe(10);
    expect(s.rings[0]?.gaps).toBe(1);
  });

  it('starts a clean trace when the target restarts or the index goes backwards', () => {
    const s = new TelemetryStore();
    for (let f = 0; f < 4; f++) s.ingestFrame(frame(f, f * 0.05, [station('A', f * 5, 5)]), f * 50);
    s.ingestFrame(frame(4, 0.05, [station('A', 0, 5, { restart: true })]), 250);
    const out = new Float32Array(RING_SAMPLES);
    expect(s.readRing(0, out)).toEqual({ startIndex: 0, length: 5 });
    // replay loop: no restart flag, index simply goes backwards
    for (let f = 5; f < 8; f++) s.ingestFrame(frame(f, f * 0.05, [station('A', f * 5, 5)]), f * 50);
    s.ingestFrame(frame(8, 0.05, [station('A', 0, 5)]), 400);
    expect(s.readRing(0, out)).toEqual({ startIndex: 0, length: 5 });
  });

  it('a late-joining client sees the flagged catch-up window as its trace start', () => {
    const s = new TelemetryStore();
    s.ingestFrame(frame(0, 5, [station('A', 72, 128, { gap: true })]), 0);
    const out = new Float32Array(RING_SAMPLES);
    expect(s.readRing(0, out)).toEqual({ startIndex: 200 - 128, length: 128 });
  });
});

describe('latch continuity (judged inside one run only)', () => {
  const alert = (tier: number, id: number, disp: number) => ({
    tier, tier_name: 'X', quorum_count: 0, latched: tier > 1, alert_id: id, dispatch_count: disp,
    false_alarm_rejections: 0, facilities: [],
    epicenter: { valid: false, lat: 0, lon: 0, origin_time_s: 0, est_mw: 0, residual_km: 0 },
  });

  it('counts a tier drop mid-run as lost, but not a scenario change', () => {
    const s = new TelemetryStore();
    s.ingestFrame(frame(0, 0, [station('A', 0, 5)], { alert: alert(0, 0, 0) }), 0);
    s.ingestFrame(frame(1, 3, [station('A', 5, 5)], { alert: alert(3, 1, 1) }), 50);
    s.ingestFrame(frame(2, 3.05, [station('A', 10, 5)], { alert: alert(3, 1, 1) }), 100);
    expect(s.continuity).toMatchObject({ lost: 0, doubleFire: 0 });
    s.ingestFrame(frame(3, 3.1, [station('A', 15, 5)], { alert: alert(0, 0, 0) }), 150);
    expect(s.continuity.lost).toBe(1);
    s.ingestFrame(frame(4, 0.05, [station('A', 0, 5)], { alert: alert(0, 0, 0), scenario_id: 1 }), 200);
    expect(s.continuity.lost).toBe(1);
  });

  it('ignores the one-tick stale alert right after a scenario restart', () => {
    const s = new TelemetryStore();
    s.ingestFrame(frame(0, 35, [station('A', 3500, 5)], { alert: alert(3, 1, 1) }), 0);
    // restart: clock back at 0 but the alert section still shows the old latch for one frame
    s.ingestFrame(frame(1, 0, [station('A', 0, 5)], { alert: alert(3, 1, 1) }), 50);
    s.ingestFrame(frame(2, 0.05, [station('A', 5, 5)], { alert: alert(0, 0, 0) }), 100);
    expect(s.continuity.lost).toBe(0);
    // ...but a genuine mid-run regression after the grace window still counts
    s.ingestFrame(frame(3, 5, [station('A', 10, 5)], { alert: alert(3, 1, 1) }), 150);
    s.ingestFrame(frame(4, 5.05, [station('A', 15, 5)], { alert: alert(0, 0, 0) }), 200);
    expect(s.continuity.lost).toBe(1);
  });

  it('flags more dispatches than alerts', () => {
    const s = new TelemetryStore();
    s.ingestFrame(frame(0, 1, [station('A', 0, 5)], { alert: alert(3, 1, 1) }), 0);
    s.ingestFrame(frame(1, 1.05, [station('A', 5, 5)], { alert: alert(3, 1, 2) }), 50);
    expect(s.continuity.doubleFire).toBe(1);
  });
});

describe('real capture (written by the C daemons through bridged)', () => {
  const { hello, frames } = loadCapture();

  it('replays with no continuity violations and a gap-free trace', () => {
    const s = new TelemetryStore();
    s.ingestHello(hello);
    frames.forEach((f, i) => s.ingestFrame(JSON.parse(JSON.stringify(f)) as Frame, i * 50));
    expect(s.continuity.lost).toBe(0);
    expect(s.continuity.doubleFire).toBe(0);
    expect(s.rings.length).toBe(5);
    expect(s.rings.every((r) => r.gaps === 0)).toBe(true);
    expect(s.frame?.alert.tier_name).toBe('CONFIRMED_QUAKE');
  });

  it('independently verifies the C-written SHA-256 chain with WebCrypto', async () => {
    const s = new TelemetryStore();
    s.ingestHello(hello);
    frames.forEach((f, i) => s.ingestFrame(f, i * 50));
    const res = await verifyChain(s.ledgerEntries());
    expect(res.problems).toEqual([]);
    expect(res.valid).toBe(true);
    expect(res.anchoredAtGenesis).toBe(true);
    expect(res.checked).toBeGreaterThanOrEqual(10);
  });

  it('detects a forged entry', async () => {
    const s = new TelemetryStore();
    s.ingestHello(hello);
    frames.forEach((f, i) => s.ingestFrame(f, i * 50));
    const entries: LedgerEntry[] = s.ledgerEntries().map((e) => ({ ...e }));
    entries[3] = { ...entries[3]!, summary: entries[3]!.summary + ' (edited)' };
    const res = await verifyChain(entries);
    expect(res.valid).toBe(false);
    expect(res.problems.join(' ')).toContain('HASH MISMATCH');
  });

  it('entryHash matches an independent Node crypto computation of the documented preimage', async () => {
    const e = frames[frames.length - 1]!.ledger_tail.entries[2]!;   // an entry the C code hashed
    const le64 = (n: number) => { const b = Buffer.alloc(8); b.writeBigUInt64LE(BigInt(n)); return b; };
    const le32 = (n: number) => { const b = Buffer.alloc(4); b.writeUInt32LE(n); return b; };
    const pre = Buffer.concat([Buffer.from(e.prev_hash, 'ascii'), le64(e.seq_no), le64(e.ts_ns), le32(e.event_code), Buffer.from(e.summary, 'utf8')]);
    expect(await entryHash(e)).toBe(createHash('sha256').update(pre).digest('hex'));
    expect(await entryHash(e)).toBe(e.hash);
  });
});

describe('geometry', () => {
  it('surface radius accounts for the 15 km source depth', () => {
    expect(surfaceRadiusKm(6.0, 1)).toBe(0); // 6 km travelled: still below the surface
    expect(surfaceRadiusKm(6.0, 2.5)).toBeCloseTo(0, 6); // exactly 15 km
    expect(surfaceRadiusKm(6.0, 10)).toBeCloseTo(Math.sqrt(3600 - 225), 6);
    expect(surfaceRadiusKm(3.45, 24)).toBeCloseTo(Math.sqrt(82.8 ** 2 - 225), 6);
  });
  it('haversine: Gorkha epicentre to Kathmandu is about 83 km', () => {
    const d = haversineKm(28.2305, 84.7314, 27.7172, 85.324);
    expect(d).toBeGreaterThan(75);
    expect(d).toBeLessThan(90);
  });
});
