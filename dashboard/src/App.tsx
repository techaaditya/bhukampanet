import { useTelemetry } from './hooks/useTelemetry';
import SeismicMap from './components/SeismicMap';

export default function App() {
  const { store, tick } = useTelemetry();
  return (
    <div className="h-full w-full">
      <SeismicMap store={store} tick={tick} />
    </div>
  );
}
