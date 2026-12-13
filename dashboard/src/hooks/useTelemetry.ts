import { useEffect, useMemo, useRef, useState } from 'react';
import type { BridgeState, WireMessage } from '../types/telemetry';
import { TelemetryStore } from '../lib/store';

const INITIAL: BridgeState = {
  ws: 'connecting',
  mode: 'unknown',
  targetConnected: false,
  networkOffline: false,
  syncing: false,
  lastSync: null,
};

function wsUrl(): string {
  const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
  return `${proto}//${location.host}/ws/telemetry`;
}

/**
 * Auto-reconnecting telemetry socket.
 *
 * Frames go straight into a TelemetryStore (mutable rings, no React state) so waveform canvases
 * can draw at 60 fps. React only re-renders on a throttled tick (~10 Hz) for the text panels.
 */
export function useTelemetry(): { store: TelemetryStore; bridge: BridgeState; tick: number } {
  const store = useMemo(() => new TelemetryStore(), []);
  const [bridge, setBridge] = useState<BridgeState>(INITIAL);
  const [tick, setTick] = useState(0);
  const bridgeRef = useRef<BridgeState>(INITIAL);

  useEffect(() => {
    let ws: WebSocket | null = null;
    let timer: ReturnType<typeof setTimeout> | null = null;
    let backoff = 300;
    let dead = false;
    let raf = 0;

    const patch = (p: Partial<BridgeState>) => {
      bridgeRef.current = { ...bridgeRef.current, ...p };
      setBridge(bridgeRef.current);
    };

    const unsub = store.subscribe(() => setTick((t) => (t + 1) % 1_000_000));

    // Coalesce store changes to one React update per animation frame at most ~10 Hz.
    const loop = () => {
      store.requestEmit(performance.now());
      raf = requestAnimationFrame(loop);
    };
    raf = requestAnimationFrame(loop);

    const connect = () => {
      if (dead) return;
      patch({ ws: 'connecting' });
      ws = new WebSocket(wsUrl());
      ws.onopen = () => {
        backoff = 300;
        patch({ ws: 'open' });
      };
      ws.onmessage = (ev: MessageEvent<string>) => {
        let msg: WireMessage;
        try {
          msg = JSON.parse(ev.data) as WireMessage;
        } catch {
          return;
        }
        const now = performance.now();
        switch (msg.type) {
          case 'hello':
            store.ingestHello(msg);
            break;
          case 'frame':
            store.ingestFrame(msg, now);
            break;
          case 'bridge':
            store.onNotice(msg);
            if (msg.event === 'welcome') {
              patch({ mode: msg.mode, targetConnected: msg.target_connected, networkOffline: msg.network_offline });
            } else if (msg.event === 'target_link') {
              patch({ targetConnected: msg.connected });
            } else if (msg.event === 'network') {
              patch({ networkOffline: msg.state === 'offline' });
            } else if (msg.event === 'sync') {
              patch(
                msg.phase === 'begin'
                  ? { syncing: true }
                  : { syncing: false, networkOffline: false, lastSync: store.lastSync },
              );
            }
            break;
          default:
            break;
        }
      };
      ws.onclose = () => {
        patch({ ws: 'closed' });
        if (!dead) {
          timer = setTimeout(connect, backoff);
          backoff = Math.min(backoff * 2, 3000);
        }
      };
      ws.onerror = () => ws?.close();
    };
    connect();

    return () => {
      dead = true;
      cancelAnimationFrame(raf);
      unsub();
      if (timer) clearTimeout(timer);
      ws?.close();
    };
  }, [store]);

  return { store, bridge, tick };
}
