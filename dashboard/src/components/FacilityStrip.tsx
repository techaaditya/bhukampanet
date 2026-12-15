import type { TelemetryStore } from '../lib/store';
import { fmt } from '../lib/format';

/**
 * Kathmandu Valley facility S-wave countdowns. Every value is the target's own
 * `alert.facilities[].s_wave_eta_s` (S arrival from the solved epicentre minus the scenario clock).
 */
export default function FacilityStrip({ store }: { store: TelemetryStore; tick: number }) {
  const f = store.frame;
  const hello = store.hello;
  if (!f || !hello) return null;
  const solved = f.alert.epicenter.valid;
  const confirmed = f.alert.tier >= 3;
  const names = new Map(hello.facilities.map((x) => [x.id, x.name]));

  return (
    <div
      className="panel pointer-events-auto absolute bottom-3 left-1/2 z-[500] flex -translate-x-1/2 divide-x divide-line shadow-[0_8px_30px_rgba(0,0,0,0.55)]"
      role="group"
      aria-label="Kathmandu Valley facility S-wave countdowns"
    >
      {f.alert.facilities.map((fac) => {
        const eta = fac.s_wave_eta_s;
        const impact = solved && eta <= 0.05;
        const color = !solved ? 'text-mute' : impact ? 'text-night' : confirmed ? 'text-crit' : 'text-warn';
        return (
          <div key={fac.id} className={`relative flex w-[132px] flex-col px-3 pb-3 pt-2 ${impact ? 'bg-crit' : ''}`}>
            <span className={`label truncate ${impact ? '!text-night' : ''}`} title={names.get(fac.id)}>
              {fac.id}
            </span>
            <span className={`big ${impact ? 'text-[26px]' : 'text-[38px]'} mt-1 ${color}`}>
              {!solved ? '—' : impact ? 'IMPACT' : <>{fmt(eta, 1)}<span className="ml-0.5 text-[18px] opacity-70">s</span></>}
            </span>
            <span className={`mt-1 truncate text-[10px] ${impact ? 'text-night' : 'text-mute'}`}>
              {!solved ? 'standby' : impact ? 'arrived' : 'to S-wave'}
            </span>
            {solved && !impact && (
              <span className="absolute inset-x-0 bottom-0 h-[3px] bg-line" aria-hidden>
                <span
                  className={`block h-full ${confirmed ? 'bg-crit' : 'bg-warn'}`}
                  style={{ width: `${Math.max(2, Math.min(100, (eta / 30) * 100))}%` }}
                />
              </span>
            )}
          </div>
        );
      })}
    </div>
  );
}
