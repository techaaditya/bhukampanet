import { useEffect, useRef } from 'react';
import { RING_SAMPLES, type TelemetryStore } from '../lib/store';
import { fmt, fmtG } from '../lib/format';

const INK = '#E6EDF3';
const P = '#38BDF8';
const CRIT = '#EF4444';
const GRID = '#1f2c3b';
const GRID_MINOR = 'rgba(134, 150, 168, 0.07)';
const MUTE = '#8B9BB0';
const AMP_FLOOR_G = 0.0005;

interface TrackState {
  scale: number; // current half-range in g (fast attack, slow decay)
}

function drawTrack(
  c: HTMLCanvasElement,
  store: TelemetryStore,
  idx: number,
  st: TrackState,
  buf: Float32Array,
  sampleRate: number,
): void {
  const dpr = window.devicePixelRatio || 1;
  const w = c.clientWidth;
  const h = c.clientHeight;
  if (w === 0 || h === 0) return;
  if (c.width !== Math.round(w * dpr) || c.height !== Math.round(h * dpr)) {
    c.width = Math.round(w * dpr);
    c.height = Math.round(h * dpr);
  }
  const g = c.getContext('2d');
  if (!g) return;
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);

  // 1-second gridlines (every sampleRate samples), baseline
  const px = w / (RING_SAMPLES - 1);
  const ring = store.rings[idx];
  const { startIndex, length } = store.readRing(idx, buf);
  const newest = ring ? ring.next - 1 : 0;
  const xOf = (abs: number) => w - (newest - abs) * px;

  g.lineWidth = 1;
  // chart-paper minor ticks every 0.1 s
  if (ring && length > 0) {
    const step = Math.max(1, Math.round(sampleRate / 10));
    g.strokeStyle = GRID_MINOR;
    g.beginPath();
    const firstMinor = Math.ceil((newest - (RING_SAMPLES - 1)) / step) * step;
    for (let a = firstMinor; a <= newest; a += step) {
      if (a % sampleRate === 0) continue;
      const x = Math.round(xOf(a)) + 0.5;
      g.moveTo(x, 0);
      g.lineTo(x, h);
    }
    g.stroke();
  }
  g.strokeStyle = GRID;
  g.beginPath();
  if (ring && length > 0) {
    const firstSec = Math.ceil((newest - (RING_SAMPLES - 1)) / sampleRate) * sampleRate;
    for (let a = firstSec; a <= newest; a += sampleRate) {
      const x = Math.round(xOf(a)) + 0.5;
      g.moveTo(x, 0);
      g.lineTo(x, h);
    }
  }
  g.moveTo(0, Math.round(h / 2) + 0.5);
  g.lineTo(w, Math.round(h / 2) + 0.5);
  g.stroke();

  if (!ring || length === 0) return;

  // autoscale: instant attack, slow release, never below a floor so noise is not blown up
  let peak = 0;
  for (let i = 0; i < length; i++) {
    const v = buf[i] ?? NaN;
    if (v === v) peak = Math.max(peak, Math.abs(v));
  }
  const target = Math.max(AMP_FLOOR_G, peak * 1.15);
  st.scale = target > st.scale ? target : st.scale * 0.97 + target * 0.03;
  const half = h / 2 - 3;
  const yOf = (v: number) => h / 2 - (v / st.scale) * half;

  const f = store.frame?.stations[idx];
  const trigIdx = f && f.triggered ? Math.round(f.trigger_time_s * sampleRate) : -1;

  g.lineWidth = 1.25;
  g.lineJoin = 'round';
  for (const pass of [0, 1] as const) {
    // pass 0: before trigger (ink); pass 1: from the trigger on (P-wave cyan)
    g.strokeStyle = pass === 0 ? INK : P;
    g.beginPath();
    let pen = false;
    for (let i = 0; i < length; i++) {
      const abs = startIndex + i;
      const inPass = trigIdx < 0 ? pass === 0 : pass === 0 ? abs <= trigIdx : abs >= trigIdx;
      const v = buf[i] ?? NaN;
      if (!inPass || v !== v) {
        pen = false;
        continue;
      }
      const x = xOf(abs);
      const y = yOf(v);
      if (pen) g.lineTo(x, y);
      else {
        g.moveTo(x, y);
        pen = true;
      }
    }
    g.stroke();
  }

  // trigger marker with its timestamp
  if (trigIdx >= startIndex && trigIdx <= newest && f) {
    const x = Math.round(xOf(trigIdx)) + 0.5;
    g.strokeStyle = CRIT;
    g.lineWidth = 1.5;
    g.beginPath();
    g.moveTo(x, 0);
    g.lineTo(x, h);
    g.stroke();
    g.fillStyle = CRIT;
    g.font = '600 10px "Cascadia Mono", Consolas, ui-monospace, monospace';
    const label = `T ${f.trigger_time_s.toFixed(2)} s`;
    const tw = g.measureText(label).width;
    g.fillText(label, x + tw + 8 > w ? x - tw - 4 : x + 4, h - 5);
  }

  // amplitude scale (honest autoscale readout)
  g.fillStyle = MUTE;
  g.font = '10px "Cascadia Mono", Consolas, ui-monospace, monospace';
  const t = `±${fmtG(st.scale).replace(' ', '')}`;
  g.fillText(t, w - g.measureText(t).width - 6, 12);
}

export default function SeismographPanel({ store, tick }: { store: TelemetryStore; tick: number }) {
  const hello = store.hello;
  const stations = hello?.stations ?? [];
  const canvases = useRef<(HTMLCanvasElement | null)[]>([]);
  const states = useRef<TrackState[]>([]);
  const buf = useRef(new Float32Array(RING_SAMPLES));
  const rate = hello?.sample_rate_hz ?? 100;

  // 60 fps draw loop straight from the store's rings: no React state, no per-frame allocation
  useEffect(() => {
    let raf = 0;
    const loop = () => {
      canvases.current.forEach((c, i) => {
        if (!c) return;
        const st = (states.current[i] ??= { scale: AMP_FLOOR_G });
        drawTrack(c, store, i, st, buf.current, rate);
      });
      raf = requestAnimationFrame(loop);
    };
    raf = requestAnimationFrame(loop);
    return () => cancelAnimationFrame(raf);
  }, [store, rate]);

  const f = store.frame;
  void tick;
  return (
    <section className="panel flex min-h-0 flex-1 flex-col" aria-label="Seismograph traces">
      <header className="flex items-center justify-between border-b border-line px-3 py-1.5">
        <span className="label">Waveforms · {rate} Hz · 6 s window</span>
        <span className="num text-[10px] text-mute">
          {store.rings.some((r) => r.gaps > 0) ? 'GAPS SHOWN AS BREAKS' : 'no sample gaps'}
        </span>
      </header>
      <div className="flex min-h-0 flex-1 flex-col divide-y divide-line">
        {stations.map((s, i) => {
          const sf = f?.stations[i];
          const trig = !!sf?.triggered;
          return (
            <div key={s.id} className="relative min-h-0 flex-1">
              <canvas ref={(el) => { canvases.current[i] = el; }} className="absolute inset-0 h-full w-full" />
              <div className="pointer-events-none absolute left-2 top-1 flex items-center gap-2">
                <span className="big text-[15px] tracking-[0.08em]">{s.id}</span>
                <span
                  className={`num px-1 text-[10px] font-semibold ${trig ? 'bg-p text-night' : 'border border-line text-mute'}`}
                  title="Short-term / long-term average ratio"
                >
                  STA/LTA {sf && sf.sta_lta > 999 ? '>999' : fmt(sf?.sta_lta, 2)}
                </span>
                {trig && <span className="num text-[10px] text-p">TRIGGERED</span>}
              </div>
            </div>
          );
        })}
        {stations.length === 0 && <div className="p-4 text-mute">Waiting for telemetry…</div>}
      </div>
    </section>
  );
}
