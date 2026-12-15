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
      className="panel pointer-events-auto absolute bottom-3 left-1/2 z-[500] flex -translate-x-1/2 divide-x divide-line"
      role="group"
      aria-label="Kathmandu Valley facility S-wave countdowns"
    >
      {f.alert.facilities.map((fac) => {
        const eta = fac.s_wave_eta_s;
        const impact = solved && eta <= 0.05;
        const color = !solved ? 'text-mute' : impact ? 'text-night' : confirmed ? 'text-crit' : 'text-warn';
        return (
          <div key={fac.id} className={`flex w-[116px] flex-col px-3 py-2 ${impact ? 'bg-crit' : ''}`}>
            <span className={`label truncate ${impact ? '!text-night' : ''}`} title={names.get(fac.id)}>
              {fac.id}
            </span>
            <span className={`num ${impact ? 'text-[17px]' : 'text-[22px]'} font-bold leading-7 ${color}`}>
              {!solved ? '—' : impact ? 'IMPACT' : `${fmt(eta, 1)} s`}
            </span>
            <span className={`truncate text-[10px] ${impact ? 'text-night' : 'text-mute'}`}>
              {!solved ? 'standby' : impact ? 'arrived' : 'to S-wave'}
            </span>
          </div>
        );
      })}
    </div>
  );
}
