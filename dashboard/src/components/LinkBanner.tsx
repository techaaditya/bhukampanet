import { useEffect, useState } from 'react';
import type { BridgeState } from '../types/telemetry';
import { api } from '../lib/api';

/** Field-link blackout / store-and-forward status, from the bridge server's own counters. */
export default function LinkBanner({ bridge }: { bridge: BridgeState }) {
  const [spooled, setSpooled] = useState(0);
  const [dropped, setDropped] = useState(0);
  const [showSync, setShowSync] = useState(false);

  useEffect(() => {
    if (!bridge.networkOffline) return;
    let live = true;
    const poll = () =>
      api.status().then((s) => {
        if (live) {
          setSpooled(s.frames_spooled_offline);
          setDropped(s.frames_dropped_offline);
        }
      }, () => undefined);
    poll();
    const id = window.setInterval(poll, 700);
    return () => { live = false; window.clearInterval(id); };
  }, [bridge.networkOffline]);

  useEffect(() => {
    if (!bridge.lastSync) return;
    setShowSync(true);
    const t = window.setTimeout(() => setShowSync(false), 10000);
    return () => window.clearTimeout(t);
  }, [bridge.lastSync]);

  if (bridge.networkOffline) {
    return (
      <div className="num flex items-center gap-3 border-b border-warn bg-panel px-4 py-1 text-[12px] text-warn" role="status">
        <b>FIELD LINK DOWN</b>
        <span>live view frozen · {spooled} frames spooled on the gateway{dropped > 0 ? ` · ${dropped} lost to ring overflow` : ''}</span>
      </div>
    );
  }
  if (bridge.syncing) {
    return <div className="num border-b border-p bg-panel px-4 py-1 text-[12px] text-p" role="status"><b>SYNCING</b> replaying spooled frames in order…</div>;
  }
  if (showSync && bridge.lastSync) {
    const s = bridge.lastSync;
    const clean = s.dropped_by_ring_overflow === 0 && s.missing_in_sequence === 0;
    return (
      <div className={`num border-b bg-panel px-4 py-1 text-[12px] ${clean ? 'border-ok text-ok' : 'border-warn text-warn'}`} role="status">
        <b>RECONCILED</b> replayed {s.replayed} frames (seq {s.first_seq ?? '—'}–{s.last_seq ?? '—'}) in {s.duration_ms} ms ·{' '}
        {s.dropped_by_ring_overflow} lost to ring overflow · {s.missing_in_sequence} missing in sequence
      </div>
    );
  }
  return null;
}
