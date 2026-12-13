/**
 * Wire types for the BhukampaNet telemetry stream.
 *
 * These mirror the JSON that `bridged` emits (qnx/common/bk_snapshot.c: bk_json_hello /
 * bk_json_frame) and the extra "bridge" notices added by host/bridge_server.py. Nothing in
 * the UI is derived from anything else: every number on screen traces back to one of these.
 */

export type RuntimeName = 'qnx8-qemu' | 'host-posix-sim' | (string & {});

export interface StationInfo {
  id: string;
  name: string;
  lat: number;
  lon: number;
}

export interface FacilityInfo {
  id: string;
  name: string;
  lat: number;
  lon: number;
}

export interface LedgerEntry {
  seq_no: number;
  ts_ns: number;
  event_code: number;
  event?: string;
  summary: string;
  prev_hash: string;
  hash: string;
}

export interface Hello {
  type: 'hello';
  protocol: number;
  runtime: RuntimeName;
  prototype: string;
  sample_rate_hz: number;
  frame_period_ms: number;
  stations: StationInfo[];
  facilities: FacilityInfo[];
  bucket_edges_us: number[];
  ledger: { count: number; entries: LedgerEntry[] } & Record<string, unknown>;
}

export type TierName = 'NOMINAL' | 'LOCAL_WATCH' | 'REGIONAL_ALERT' | 'CONFIRMED_QUAKE';

export interface FacilityEta {
  id: string;
  s_wave_eta_s: number;
}

export interface Epicenter {
  valid: boolean;
  lat: number;
  lon: number;
  origin_time_s: number;
  est_mw: number;
  residual_km: number;
}

export interface AlertBlock {
  tier: number;
  tier_name: TierName | (string & {});
  quorum_count: number;
  latched: boolean;
  alert_id: number;
  dispatch_count: number;
  false_alarm_rejections: number;
  epicenter: Epicenter;
  facilities: FacilityEta[];
}

export interface StationFrame {
  id: string;
  /** Absolute index (since scenario start) of samples[0]. */
  first_index: number;
  /** Target says its sample counter restarted (scenario reset). */
  restart: boolean;
  /** Target could not supply every sample since the last frame. */
  gap: boolean;
  samples: number[];
  filtered_g: number;
  sta_lta: number;
  triggered: boolean;
  trigger_time_s: number;
  peak_g: number;
  pd_cm: number;
  tau_c_s: number;
}

export interface LatencyBlock {
  count: number;
  p50_us: number;
  p95_us: number;
  p99_us: number;
  max_us: number;
  deadline_misses: number;
  histogram?: number[];
}

export interface StatsBlock {
  detect_to_quorum: LatencyBlock;
  sample_to_detect: LatencyBlock;
  supervisor_restarts: number;
  last_restart_ms: number;
}

export interface Frame {
  type: 'frame';
  runtime: RuntimeName;
  seq: number;
  ts_ns: number;
  scenario: string;
  scenario_id: number;
  sim_time_s: number;
  frame_idx: number;
  best_effort_mode: boolean;
  storm_active: boolean;
  storm_mode: 'off' | 'protected' | 'unprotected' | (string & {});
  fault: string;
  alert: AlertBlock;
  stations: StationFrame[];
  stats: StatsBlock;
  ledger_tail: { total: number; chain_ok: boolean; entries: LedgerEntry[] };
  /** Set by the bridge server when a frame is delivered from the offline spool. */
  replayed?: boolean;
}

/** Notices injected by host/bridge_server.py (not by bridged). */
export type BridgeNotice =
  | { type: 'bridge'; event: 'welcome'; mode: 'live' | 'replay'; target_connected: boolean; network_offline: boolean }
  | { type: 'bridge'; event: 'target_link'; connected: boolean }
  | { type: 'bridge'; event: 'network'; state: 'offline' | 'online' }
  | { type: 'bridge'; event: 'sync'; phase: 'begin'; queued: number; dropped: number }
  | ({ type: 'bridge'; event: 'sync'; phase: 'end' } & SyncResult)
  | { type: 'bridge'; event: 'replay_end'; lines: number };

export interface SyncResult {
  replayed: number;
  dropped_by_ring_overflow: number;
  missing_in_sequence: number;
  first_seq: number | null;
  last_seq: number | null;
  duration_ms: number;
}

export type WireMessage = Hello | Frame | BridgeNotice | { type: 'ack'; ok: boolean; message: string };

// ---- REST responses -------------------------------------------------------

export interface ControlResponse {
  ok: boolean;
  ack: { ok: boolean; error_code: number; message: string };
}

export interface VerifyResponse {
  valid: boolean;
  checked_entries: number;
  head_hash: string | null;
  first_seq_no: number | null;
  last_seq_no: number | null;
  anchored_at_genesis: boolean;
  problems: string[];
  ledger_sessions: number;
  ledger_conflicts: number;
  verified_by: string;
}

export interface BridgeStatus {
  mode: 'live' | 'replay';
  runtime: RuntimeName | null;
  target_connected: boolean;
  network_offline: boolean;
  frames_received: number;
  frames_spooled_offline: number;
  frames_dropped_offline: number;
  frame_seq_gaps: number;
  last_sync: (SyncResult & { offline: boolean }) | null;
}

// ---- derived UI model -----------------------------------------------------

export type ConnState = 'connecting' | 'open' | 'closed';

export interface BridgeState {
  ws: ConnState;
  mode: 'live' | 'replay' | 'unknown';
  targetConnected: boolean;
  networkOffline: boolean;
  syncing: boolean;
  lastSync: SyncResult | null;
}
