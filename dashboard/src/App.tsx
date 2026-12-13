import { useTelemetry } from './hooks/useTelemetry';

export default function App() {
  const { store, bridge } = useTelemetry();
  const f = store.frame;
  return (
    <div className="flex h-full flex-col items-center justify-center gap-2 text-mute">
      <div className="label">BhukampaNet observatory</div>
      <div className="num text-ink">
        bridge {bridge.ws} · target {bridge.targetConnected ? 'linked' : 'down'} ·{' '}
        {f ? `frame ${f.seq} · ${f.runtime} · ${f.alert.tier_name}` : 'waiting for telemetry'}
      </div>
    </div>
  );
}
