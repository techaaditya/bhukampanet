import { useEffect, useRef, useState } from 'react';
import { Pin, PinOff } from 'lucide-react';
import type { TelemetryStore } from '../lib/store';
import type { LatencyBlock } from '../types/telemetry';
import { fmtUs } from '../lib/format';

interface Pinned {
  hist: number[];
  p50: number;
  p99: number;
  max: number;
  label: string;
}

function Row({ name, b }: { name: string; b: LatencyBlock | undefined }) {
  const miss = b?.deadline_misses ?? 0;
  return (
    <tr className="border-t border-line">
      <td className="py-1 pr-2 text-[11px] text-mute">{name}</td>
      <td className="num px-1 text-right">{fmtUs(b?.p50_us)}</td>
      <td className="num px-1 text-right">{fmtUs(b?.p95_us)}</td>
      <td className="num px-1 text-right font-bold">{fmtUs(b?.p99_us)}</td>
      <td className="num px-1 text-right">{fmtUs(b?.max_us)}</td>
      <td className={`num pl-1 text-right ${miss > 0 ? 'font-bold text-crit' : ''}`}>{miss}</td>
    </tr>
  );
}

function drawHist(
  c: HTMLCanvasElement,
  edges: number[],
  hist: number[],
  pinned: Pinned | null,
): void {
  const dpr = window.devicePixelRatio || 1;
  const w = c.clientWidth;
  const h = c.clientHeight;
  if (!w || !h) return;
  if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) {
    c.width = Math.round(w * dpr);
    c.height = Math.round(h * dpr);
  }
  const g = c.getContext('2d');
  if (!g) return;
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  const n = hist.length;
  if (n === 0) return;
  const padB = 16;
  const plotH = h - padB - 4;
  const bw = w / n;
  const total = hist.reduce((a, b) => a + b, 0) || 1;
  const ptotal = pinned ? pinned.hist.reduce((a, b) => a + b, 0) || 1 : 1;
  let peak = 0.02;
  hist.forEach((v) => (peak = Math.max(peak, v / total)));
  pinned?.hist.forEach((v) => (peak = Math.max(peak, v / ptotal)));

  // reference gridlines
  g.strokeStyle = '#1b2635';
  g.lineWidth = 1;
  g.fillStyle = '#8B9BB0';
  g.font = '10px "Cascadia Mono", Consolas, ui-monospace, monospace';
  for (const us of [10, 100, 1000, 10000]) {
    const bi = edges.findIndex((e) => e >= us);
    if (bi < 0) continue;
    const x = Math.round(bi * bw) + 0.5;
    g.beginPath();
    g.moveTo(x, 0);
    g.lineTo(x, h - padB);
    g.stroke();
    g.fillText(us >= 1000 ? `${us / 1000} ms` : `${us} µs`, Math.min(x + 3, w - 34), h - 4);
  }

  // live bars
  g.fillStyle = '#38BDF8';
  hist.forEach((v, i) => {
    const bh = (v / total / peak) * plotH;
    if (bh > 0) g.fillRect(i * bw + 1, h - padB - bh, Math.max(1, bw - 2), Math.max(1, bh));
  });
  // pinned reference as an outline
  if (pinned) {
    g.strokeStyle = '#F59E0B';
    g.lineWidth = 1.5;
    g.beginPath();
    pinned.hist.forEach((v, i) => {
      const y = h - padB - (v / ptotal / peak) * plotH;
      if (i === 0) g.moveTo(i * bw, y);
      g.lineTo(i * bw, y);
      g.lineTo((i + 1) * bw, y);
    });
    g.stroke();
  }
}

export default function DeterminismPanel({ store, tick }: { store: TelemetryStore; tick: number }) {
  const f = store.frame;
  const hello = store.hello;
  const stats = f?.stats;
  const canvas = useRef<HTMLCanvasElement>(null);
  const [pinned, setPinned] = useState<Pinned | null>(null);
  const isQnx = f?.runtime?.startsWith('qnx') ?? false;
  const hist = stats?.detect_to_quorum.histogram ?? [];

  useEffect(() => {
    if (canvas.current && hello) drawHist(canvas.current, hello.bucket_edges_us, hist, pinned);
  });

  const pin = () => {
    if (!stats?.detect_to_quorum.histogram) return;
    const b = stats.detect_to_quorum;
    const mode = f?.best_effort_mode ? 'best-effort' : 'real-time';
    const storm = f?.storm_active ? `, storm ${f.storm_mode}` : ', no storm';
    setPinned({ hist: [...(b.histogram ?? [])], p50: b.p50_us, p99: b.p99_us, max: b.max_us, label: `${mode}${storm}` });
  };

  const c = store.continuity;
  const clean = c.lost === 0 && c.doubleFire === 0;
  void tick;

  return (
    <section className="panel flex flex-col" aria-label="Determinism and self-healing">
      <header className="flex flex-wrap items-center gap-2 border-b border-line px-3 py-1.5">
        <span className="label mr-auto">Determinism · {isQnx ? 'ClockCycles()' : 'clock_gettime'}</span>
        <span className={`num px-1.5 text-[10px] font-bold ${f?.best_effort_mode ? 'bg-warn text-night' : 'border border-ok text-ok'}`}>
          {f?.best_effort_mode ? 'BEST-EFFORT' : isQnx ? 'SCHED_FIFO' : 'SIM · NO RT'}
        </span>
        <span className={`num px-1.5 text-[10px] font-bold ${f?.storm_active ? 'bg-crit text-night' : 'border border-line text-mute'}`}>
          {f?.storm_active ? `CPU STORM · ${(f.storm_mode ?? '').toUpperCase()}` : 'NO STORM'}
        </span>
      </header>

      <div className="px-3 pt-2">
        <table className="w-full border-collapse">
          <thead>
            <tr className="label text-right">
              <th className="text-left font-semibold">Interval</th>
              <th className="font-semibold">p50</th>
              <th className="font-semibold">p95</th>
              <th className="font-semibold">p99</th>
              <th className="font-semibold">max</th>
              <th className="font-semibold" title="Deadline misses">miss</th>
            </tr>
          </thead>
          <tbody>
            <Row name="trigger → quorum" b={stats?.detect_to_quorum} />
            <Row name="sample → detect" b={stats?.sample_to_detect} />
          </tbody>
        </table>
      </div>

      <div className="px-3 pb-1 pt-2">
        <div className="mb-1 flex items-center gap-2">
          <span className="label mr-auto">Trigger → quorum latency distribution</span>
          {pinned && (
            <span className="num text-[10px] text-warn" title={`p50 ${fmtUs(pinned.p50)} · p99 ${fmtUs(pinned.p99)} · max ${fmtUs(pinned.max)}`}>
              ref: {pinned.label}
            </span>
          )}
          <button
            type="button"
            onClick={pinned ? () => setPinned(null) : pin}
            className="flex items-center gap-1 border border-line px-1.5 py-0.5 text-[10px] text-mute hover:text-ink"
            title={pinned ? 'Clear the reference histogram' : 'Pin the current histogram as a reference to compare against another run'}
          >
            {pinned ? <PinOff size={11} /> : <Pin size={11} />}
            {pinned ? 'Clear ref' : 'Pin ref'}
          </button>
        </div>
        <canvas ref={canvas} className="h-[84px] w-full" />
        <div className="num text-[10px] text-mute">n = {stats?.detect_to_quorum.count ?? 0} samples · bars normalised to share</div>
      </div>

      <div className="mt-auto grid grid-cols-[1fr_1fr_1.6fr] divide-x divide-line border-t border-line">
        <div className="px-3 py-2">
          <div className="label">Supervisor restarts</div>
          <div className="num text-[20px] font-bold leading-6">{stats?.supervisor_restarts ?? 0}</div>
        </div>
        <div className="px-3 py-2">
          <div className="label">Last recovery</div>
          <div className="num text-[20px] font-bold leading-6">
            {stats && stats.supervisor_restarts > 0 ? `${stats.last_restart_ms} ms` : '—'}
          </div>
        </div>
        <div className="px-3 py-2" title="Observed by this page: a latched alert never regressing inside a run, and dispatches never exceeding alerts">
          <div className="label">SHM latch continuity</div>
          <div className={`num text-[12px] font-bold leading-6 ${clean ? 'text-ok' : 'text-crit'}`}>
            {c.lost} LOST / {c.doubleFire} DOUBLE-FIRE
          </div>
        </div>
      </div>
    </section>
  );
}
