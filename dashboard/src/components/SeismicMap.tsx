import { useEffect, useRef, useState } from 'react';
import L from 'leaflet';
import type { TelemetryStore } from '../lib/store';
import { GraticuleLayer } from '../lib/graticule';
import { SOURCE_DEPTH_KM, VP_KMS, VS_KMS, surfaceRadiusKm } from '../lib/geo';
import { scenarioTruth } from '../lib/scenarios';
import { fmt, fmtCoord } from '../lib/format';
import FacilityStrip from './FacilityStrip';

const CENTER: L.LatLngTuple = [27.85, 85.15];
// Third-party raster tiles are OPT-IN (they need a provider account/key and an uplink):
//   VITE_TILE_URL="https://{s}.example/{z}/{x}/{y}.png" VITE_TILE_ATTRIBUTION="..." npm run dev
// Without it the map is the offline coordinate grid, which always works.
const TILE_URL = (import.meta.env.VITE_TILE_URL as string | undefined) || '';
const TILE_ATTRIBUTION = (import.meta.env.VITE_TILE_ATTRIBUTION as string | undefined) || '';

type Basemap = 'grid' | 'loading' | 'ok' | 'offline';

const crosshairSvg = (color: string) =>
  `<svg width="32" height="32" viewBox="0 0 32 32" fill="none" stroke="${color}" stroke-width="2">
     <circle cx="16" cy="16" r="9"/><path d="M16 1v9M16 22v9M1 16h9M22 16h9"/></svg>`;

export default function SeismicMap({ store, tick }: { store: TelemetryStore; tick: number }) {
  const host = useRef<HTMLDivElement>(null);
  const [basemap, setBasemap] = useState<Basemap>(TILE_URL ? 'loading' : 'grid');
  const api = useRef<{
    map: L.Map;
    grid: GraticuleLayer;
    stations: Map<string, L.Marker>;
    facilities: Map<string, L.Marker>;
    epi: L.Marker | null;
    truthPin: L.Marker | null;
    pCircle: L.Circle;
    sCircle: L.Circle;
    helloSeen: unknown;
    truthFor: number | null;
  } | null>(null);

  // ---- create the map once
  useEffect(() => {
    const el = host.current;
    if (!el) return;
    const map = L.map(el, { center: CENTER, zoom: 9, zoomControl: false, attributionControl: !!TILE_URL, preferCanvas: true });
    L.control.zoom({ position: 'bottomright' }).addTo(map);
    // Facility labels collide inside the valley at regional zoom; show them once zoomed in.
    const syncZoomClass = () => el.classList.toggle('zoom-far', map.getZoom() < 11);
    map.on('zoomend', syncZoomClass);
    syncZoomClass();
    map.attributionControl?.setPrefix(false);
    const grid = new GraticuleLayer().addTo(map);
    grid.setBoost(!TILE_URL);

    let loaded = 0;
    let errors = 0;
    let t = 0;
    if (TILE_URL) {
      const tiles = L.tileLayer(TILE_URL, { subdomains: 'abcd', maxZoom: 14, attribution: TILE_ATTRIBUTION });
      tiles.on('tileload', () => {
        loaded += 1;
        setBasemap('ok');
        grid.setBoost(false);
      });
      tiles.on('tileerror', () => {
        errors += 1;
        if (loaded === 0 && errors >= 3) {
          setBasemap('offline');
          grid.setBoost(true);
        }
      });
      tiles.addTo(map);
      t = window.setTimeout(() => {
        if (loaded === 0) {
          setBasemap('offline');
          grid.setBoost(true);
        }
      }, 6000);
    }

    const pCircle = L.circle(CENTER, { radius: 1, color: '#38BDF8', weight: 1.6, dashArray: '7 6', fill: false, interactive: false });
    const sCircle = L.circle(CENTER, { radius: 1, color: '#EF4444', weight: 2.6, fillColor: '#EF4444', fillOpacity: 0.07, interactive: false });
    api.current = { map, grid, stations: new Map(), facilities: new Map(), epi: null, truthPin: null, pCircle, sCircle, helloSeen: null, truthFor: null };

    return () => {
      window.clearTimeout(t);
      map.remove();
      api.current = null;
    };
  }, []);

  // ---- imperative updates: markers on every telemetry tick
  useEffect(() => {
    const a = api.current;
    const hello = store.hello;
    const f = store.frame;
    if (!a || !hello) return;

    if (a.helloSeen !== hello) {
      a.helloSeen = hello;
      a.stations.forEach((m) => m.remove());
      a.facilities.forEach((m) => m.remove());
      a.stations.clear();
      a.facilities.clear();
      for (const s of hello.stations) {
        const icon = L.divIcon({
          className: '',
          iconSize: [0, 0],
          html: `<div class="stn" data-state="nominal"><span class="pulse"></span><span class="ring"></span><span class="dot"></span><span class="lbl">${s.id}</span><span class="badge">NOISE REJECTED</span></div>`,
        });
        const m = L.marker([s.lat, s.lon], { icon, keyboard: false, title: `${s.id} ${s.name}` }).addTo(a.map);
        a.stations.set(s.id, m);
      }
      for (const fa of hello.facilities) {
        const icon = L.divIcon({ className: '', iconSize: [0, 0], html: `<div class="fac"><span class="sq"></span><span class="lbl">${fa.id}</span></div>` });
        const m = L.marker([fa.lat, fa.lon], { icon, keyboard: false, title: fa.name, zIndexOffset: -100 }).addTo(a.map);
        a.facilities.set(fa.id, m);
      }
    }
    if (!f) return;

    const now = performance.now();
    for (const sf of f.stations) {
      const el = a.stations.get(sf.id)?.getElement()?.firstElementChild as HTMLElement | null | undefined;
      if (!el) continue;
      const rejected = (store.rejectedUntil.get(sf.id) ?? 0) > now;
      const state = sf.triggered ? 'triggered' : rejected ? 'rejected' : 'nominal';
      if (el.dataset.state !== state) el.dataset.state = state;
    }

    // epicentre crosshair
    const ep = f.alert.epicenter;
    if (ep.valid) {
      const regional = f.alert.tier < 3;
      const html = `<div class="epi ${regional ? 'regional' : ''}">${crosshairSvg(regional ? '#F59E0B' : '#EF4444')}<span class="mw" title="Illustrative, uncalibrated Pd scaling on synthetic data">M<sub>w</sub> ${fmt(ep.est_mw, 1)}*</span></div>`;
      if (!a.epi) {
        a.epi = L.marker([ep.lat, ep.lon], { icon: L.divIcon({ className: '', iconSize: [0, 0], html }), keyboard: false, zIndexOffset: 1000 }).addTo(a.map);
      } else {
        a.epi.setLatLng([ep.lat, ep.lon]);
        const root = a.epi.getElement();
        if (root && root.dataset.sig !== html) {
          root.innerHTML = html;
          root.dataset.sig = html;
        }
      }
      if (!a.map.hasLayer(a.pCircle)) {
        a.pCircle.addTo(a.map);
        a.sCircle.addTo(a.map);
      }
      a.pCircle.setLatLng([ep.lat, ep.lon]);
      a.sCircle.setLatLng([ep.lat, ep.lon]);
    } else {
      a.epi?.remove();
      a.epi = null;
      a.pCircle.remove();
      a.sCircle.remove();
    }

    // synthetic ground truth pin (only for the two synthetic quakes)
    if (a.truthFor !== f.scenario_id) {
      a.truthFor = f.scenario_id;
      a.truthPin?.remove();
      a.truthPin = null;
      const t = scenarioTruth(f.scenario_id);
      if (t) {
        a.truthPin = L.marker([t.lat, t.lon], {
          icon: L.divIcon({ className: '', iconSize: [0, 0], html: '<div class="truth-pin"><span class="x"></span><span class="lbl">SYNTHETIC TRUTH</span></div>' }),
          keyboard: false,
          interactive: false,
          zIndexOffset: -200,
        }).addTo(a.map);
      }
    }
  }, [tick, store]);

  // ---- 60 fps wavefront radii (between telemetry frames the clock is extrapolated <=120 ms)
  useEffect(() => {
    let raf = 0;
    const loop = () => {
      const a = api.current;
      const f = store.frame;
      if (a && f && f.alert.epicenter.valid) {
        const elapsed = store.simTimeAt(performance.now()) - f.alert.epicenter.origin_time_s;
        a.pCircle.setRadius(Math.max(1, surfaceRadiusKm(VP_KMS, elapsed) * 1000));
        a.sCircle.setRadius(Math.max(1, surfaceRadiusKm(VS_KMS, elapsed) * 1000));
      }
      raf = requestAnimationFrame(loop);
    };
    raf = requestAnimationFrame(loop);
    return () => cancelAnimationFrame(raf);
  }, [store]);

  const f = store.frame;
  const ep = f?.alert.epicenter;
  return (
    <div className="relative h-full w-full">
      <div ref={host} className="h-full w-full" aria-label="Central Nepal seismic map" />

      {/* HUD */}
      <div className="panel pointer-events-none absolute left-3 top-3 z-[500] min-w-[210px] px-3 py-2">
        <div className="label">Scenario clock</div>
        <div className="big mt-0.5 text-[30px]">T+ {fmt(f?.sim_time_s, 2)}<span className="ml-1 text-[16px] opacity-60">s</span></div>
        {ep?.valid ? (
          <div className="num mt-1 text-[11px] leading-4 text-mute">
            <div>{fmtCoord(ep.lat, 'N', 'S')} {fmtCoord(ep.lon, 'E', 'W')}</div>
            <div>t₀ {fmt(ep.origin_time_s, 2)} s · fit {fmt(ep.residual_km, 2)} km · n={f?.alert.quorum_count}</div>
          </div>
        ) : (
          <div className="mt-1 text-[11px] text-mute">No epicentre: needs 2 causally consistent stations</div>
        )}
      </div>

      {basemap === 'offline' && (
        <div className="panel pointer-events-none absolute right-3 top-3 z-[500] border-warn px-2 py-1 text-[11px] font-semibold tracking-wide text-warn">
          BASEMAP OFFLINE · COORDINATE GRID ONLY
        </div>
      )}

      {basemap === 'grid' && (
        <div className="pointer-events-none absolute right-3 top-3 z-[500] text-[10px] font-semibold uppercase tracking-[0.12em] text-mute">
          Offline coordinate grid · WGS84
        </div>
      )}

      <div className="panel pointer-events-none absolute bottom-3 left-3 z-[500] px-3 py-2 text-[11px] leading-5">
        <div className="flex items-center gap-2">
          <svg width="26" height="6"><line x1="0" y1="3" x2="26" y2="3" stroke="#38BDF8" strokeWidth="1.6" strokeDasharray="5 4" /></svg>
          <span className="num">P {fmt(VP_KMS, 2)} km/s</span>
        </div>
        <div className="flex items-center gap-2">
          <svg width="26" height="6"><line x1="0" y1="3" x2="26" y2="3" stroke="#EF4444" strokeWidth="2.6" /></svg>
          <span className="num">S {fmt(VS_KMS, 2)} km/s</span>
        </div>
        <div className="text-mute">surface radius at {fmt(SOURCE_DEPTH_KM, 0)} km depth</div>
      </div>

      <FacilityStrip store={store} tick={tick} />
    </div>
  );
}
