import { useTelemetry } from './hooks/useTelemetry';
import TopControlBar from './components/TopControlBar';
import LinkBanner from './components/LinkBanner';
import SeismicMap from './components/SeismicMap';
import SeismographPanel from './components/SeismographPanel';
import DeterminismPanel from './components/DeterminismPanel';
import LedgerDrawer from './components/LedgerDrawer';

export default function App() {
  const { store, bridge, tick } = useTelemetry();
  return (
    <div className="flex h-full w-full flex-col">
      <TopControlBar store={store} bridge={bridge} tick={tick} />
      <LinkBanner bridge={bridge} />
      <div className="flex min-h-0 flex-1">
        <main className="min-w-0 flex-1">
          <SeismicMap store={store} tick={tick} />
        </main>
        <aside className="flex w-[460px] shrink-0 flex-col gap-px border-l border-line bg-line">
          <SeismographPanel store={store} tick={tick} />
          <DeterminismPanel store={store} tick={tick} />
        </aside>
      </div>
      <LedgerDrawer store={store} tick={tick} />
    </div>
  );
}
