import { useCallback, useEffect, useRef, useState } from 'react';
import { Download, RotateCcw, Skull, Wifi, WifiOff, Zap } from 'lucide-react';
import type { TelemetryStore } from '../lib/store';
import type { BridgeState } from '../types/telemetry';
import { api, ApiError } from '../lib/api';
import { SCENARIO_LABEL, SCENARIO_NAMES, type ScenarioName } from '../lib/scenarios';

function runtimePill(store: TelemetryStore, bridge: BridgeState): { text: string; cls: string } {
  const rt = store.frame?.runtime ?? store.hello?.runtime;
  if (bridge.ws !== 'open') return { text: 'BRIDGE OFFLINE', cls: 'bg-crit text-night' };
  if (!rt) return { text: 'NO TELEMETRY', cls: 'border border-line text-mute' };
  const qnx = rt.startsWith('qnx');
  if (bridge.mode === 'replay') {
    return { text: qnx ? 'RECORDED QNX REPLAY' : 'RECORDED POSIX SIM REPLAY', cls: 'border border-warn text-warn' };
  }
  if (!bridge.targetConnected) return { text: 'TARGET LINK DOWN', cls: 'bg-crit text-night' };
  return qnx ? { text: 'QNX 8.0 QEMU LIVE', cls: 'bg-ok text-night' } : { text: 'POSIX SIM', cls: 'border border-warn text-warn' };
}

function tierBanner(store: TelemetryStore): { text: string; cls: string } {
  const f = store.frame;
  if (!f) return { text: 'AWAITING DATA', cls: 'border border-line text-mute' };
  switch (f.alert.tier) {
    case 3: return { text: 'CONFIRMED QUAKE', cls: 'bg-crit text-night' };
    case 2: return { text: 'REGIONAL ALERT', cls: 'bg-warn text-night' };
    case 1: return { text: 'LOCAL WATCH', cls: 'bg-p text-night' };
    default:
      return store.noiseRejectedUntil > performance.now()
        ? { text: 'LOCAL NOISE REJECTED', cls: 'border border-warn text-warn' }
        : { text: 'NOMINAL', cls: 'border border-ok text-ok' };
  }
}

function Btn(props: {
  onClick: () => void;
  disabled?: boolean;
  active?: boolean;
  danger?: boolean;
  title: string;
  children: React.ReactNode;
}) {
  const { onClick, disabled, active, danger, title, children } = props;
  const base = 'flex items-center gap-1.5 whitespace-nowrap border px-1.5 py-1.5 font-display text-[12px] font-semibold uppercase tracking-[0.03em] transition-colors disabled:cursor-not-allowed disabled:opacity-40';
  const tone = active
    ? 'border-warn bg-warn text-night'
    : danger
      ? 'border-line text-ink hover:border-crit hover:text-crit'
      : 'border-line text-ink hover:border-mute';
  return (
    <button type="button" onClick={onClick} disabled={disabled} title={title} className={`${base} ${tone}`}>
      {children}
    </button>
  );
}

export default function TopControlBar({ store, bridge, tick }: { store: TelemetryStore; bridge: BridgeState; tick: number }) {
  const f = store.frame;
  const [toast, setToast] = useState<{ text: string; ok: boolean } | null>(null);
  const [busy, setBusy] = useState(false);
  const [stormMode, setStormMode] = useState<'protected' | 'unprotected'>('protected');
  const hide = useRef<number | null>(null);

  const say = useCallback((text: string, ok: boolean) => {
    setToast({ text, ok });
    if (hide.current) window.clearTimeout(hide.current);
    hide.current = window.setTimeout(() => setToast(null), 4000);
  }, []);
  useEffect(() => () => { if (hide.current) window.clearTimeout(hide.current); }, []);

  const run = useCallback(
    async (label: string, fn: () => Promise<unknown>) => {
      setBusy(true);
      try {
        await fn();
        say(`${label}: acknowledged by the target`, true);
      } catch (e) {
        say(`${label}: ${e instanceof ApiError ? e.message : 'failed'}`, false);
      } finally {
        setBusy(false);
      }
    },
    [say],
  );

  const replay = bridge.mode === 'replay';
  const noTarget = replay || !bridge.targetConnected || bridge.ws !== 'open';
  const ro = replay ? 'Replay is read-only: no live target attached' : !bridge.targetConnected ? 'Target link is down' : '';
  const rt = runtimePill(store, bridge);
  const tier = tierBanner(store);
  const activeScenario = f ? SCENARIO_NAMES[f.scenario_id] : undefined;
  const stormOn = !!f?.storm_active;
  void tick;

  return (
    <header className="relative flex h-14 shrink-0 items-center gap-1.5 border-b border-line bg-panel px-3">
      <div className="flex shrink-0 items-center gap-2">
        <svg width="30" height="22" viewBox="0 0 26 20" aria-hidden>
          <polyline points="1,11 6,11 8.5,4 12,17 15,1.5 18.5,14 21,11 25,11" fill="none" stroke="#38BDF8" strokeWidth="2" strokeLinejoin="round" />
        </svg>
        <span className="big text-[19px] tracking-[0.1em]">BHUKAMPA<span className="text-p">NET</span></span>
        <span className={`num whitespace-nowrap px-1.5 py-0.5 text-[10px] font-bold ${rt.cls}`}>
          {rt.text.includes('LIVE') && <span className="live-dot" aria-hidden />}
          {rt.text}
        </span>
        <span
          className={`num whitespace-nowrap px-2 py-0.5 text-[11px] font-bold ${tier.cls} ${f && f.alert.tier >= 3 ? 'tier-hot' : ''}`}
          role="status"
        >
          {tier.text}
        </span>
      </div>

      <nav className="mx-auto flex shrink-0 gap-0.5" aria-label="Scenario">
        {SCENARIO_NAMES.map((n: ScenarioName) => (
          <Btn
            key={n}
            active={activeScenario === n}
            disabled={noTarget || busy}
            title={ro || `Switch the target to ${SCENARIO_LABEL[n]}`}
            onClick={() => void run(`Scenario ${SCENARIO_LABEL[n]}`, () => api.scenario(n))}
          >
            {SCENARIO_LABEL[n]}
          </Btn>
        ))}
      </nav>

      <div className="flex shrink-0 items-center gap-1">
        <div className="flex">
          <Btn
            active={stormOn}
            disabled={noTarget || busy}
            title={ro || (stormOn ? 'Stop the CPU contention storm' : `Start a CPU storm (${stormMode}) at the target`)}
            onClick={() => void run(stormOn ? 'Storm off' : `Storm ${stormMode}`, () => api.storm(!stormOn, stormMode))}
          >
            <span className="hidden min-[1560px]:inline-flex"><Zap size={13} /></span> CPU Storm
          </Btn>
          <select
            aria-label="Storm mode"
            value={stormMode}
            onChange={(e) => setStormMode(e.target.value as 'protected' | 'unprotected')}
            disabled={noTarget || stormOn}
            title="protected: stormd runs below the real-time tasks. unprotected: stormd competes at equal priority."
            className="-ml-px border border-line bg-panel px-1 text-[11px] text-mute disabled:opacity-40"
          >
            <option value="protected">protected</option>
            <option value="unprotected">unprotected</option>
          </select>
        </div>
        <Btn danger disabled={noTarget || busy} title={ro || 'SIGKILL quorumd; supervisord respawns it and the alert latch is restored from shared memory'} onClick={() => void run('Kill quorumd', () => api.kill('quorumd'))}>
          <span className="hidden min-[1560px]:inline-flex"><Skull size={13} /></span> Kill quorumd
        </Btn>
        <Btn
          active={bridge.networkOffline}
          disabled={bridge.ws !== 'open' || bridge.syncing}
          title="Simulate a field link blackout: frames are spooled locally, then flushed and reconciled on reconnect"
          onClick={() => void run(bridge.networkOffline ? 'Link restored' : 'Link down', () => (bridge.networkOffline ? api.online() : api.offline()))}
        >
          <span className="hidden min-[1560px]:inline-flex">{bridge.networkOffline ? <WifiOff size={13} /> : <Wifi size={13} />}</span> Offline Sync
        </Btn>
        <Btn disabled={noTarget || busy} title={ro || 'Restart the scenario and clear the alert latch'} onClick={() => void run('Reset latches', () => api.reset())}>
          <span className="hidden min-[1560px]:inline-flex"><RotateCcw size={13} /></span> Reset Latches
        </Btn>
        <a
          href={api.reportUrl}
          className="flex items-center gap-1.5 whitespace-nowrap border border-line px-1.5 py-1.5 font-display text-[12px] font-semibold uppercase tracking-[0.03em] text-ink hover:border-mute"
          title="Download the standalone HTML incident report"
        >
          <span className="hidden min-[1560px]:inline-flex"><Download size={13} /></span> Export Report
        </a>
      </div>

      {toast && (
        <div
          role="status"
          aria-live="polite"
          className={`num absolute left-1/2 top-full z-[900] mt-1 -translate-x-1/2 border px-3 py-1 text-[11px] ${toast.ok ? 'border-ok bg-panel text-ok' : 'border-crit bg-panel text-crit'}`}
        >
          {toast.text}
        </div>
      )}
    </header>
  );
}
