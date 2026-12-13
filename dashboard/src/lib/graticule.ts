import L from 'leaflet';

/**
 * Canvas lat/lon graticule drawn directly from map projection math. It needs no network, so
 * when the CartoDB basemap cannot load (field laptop, no uplink) the map still shows a crisp,
 * correctly-georeferenced coordinate grid instead of a blank rectangle.
 */
export class GraticuleLayer extends L.Layer {
  private canvas: HTMLCanvasElement | null = null;
  private boosted = false;

  /** Make the grid more prominent (used when the tile basemap is unavailable). */
  setBoost(on: boolean): void {
    this.boosted = on;
    this.redraw();
  }

  onAdd(map: L.Map): this {
    const c = L.DomUtil.create('canvas', 'leaflet-graticule') as HTMLCanvasElement;
    c.style.pointerEvents = 'none';
    c.style.position = 'absolute';
    this.canvas = c;
    map.getPanes().overlayPane.appendChild(c);
    map.on('move zoom resize viewreset', this.redraw, this);
    this.redraw();
    return this;
  }

  onRemove(map: L.Map): this {
    map.off('move zoom resize viewreset', this.redraw, this);
    this.canvas?.remove();
    this.canvas = null;
    return this;
  }

  private step(zoom: number): number {
    if (zoom >= 11) return 0.1;
    if (zoom >= 10) return 0.25;
    if (zoom >= 8) return 0.5;
    return 1;
  }

  redraw = (): void => {
    const map = this._map as L.Map | undefined;
    const c = this.canvas;
    if (!map || !c) return;
    const size = map.getSize();
    const dpr = window.devicePixelRatio || 1;
    if (c.width !== size.x * dpr || c.height !== size.y * dpr) {
      c.width = size.x * dpr;
      c.height = size.y * dpr;
      c.style.width = `${size.x}px`;
      c.style.height = `${size.y}px`;
    }
    L.DomUtil.setPosition(c, map.containerPointToLayerPoint([0, 0]));
    const g = c.getContext('2d');
    if (!g) return;
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, size.x, size.y);

    const b = map.getBounds();
    const step = this.step(map.getZoom());
    const lineA = this.boosted ? 0.9 : 0.45;
    g.lineWidth = 1;
    g.font = '10px "Cascadia Mono", Consolas, ui-monospace, monospace';
    g.fillStyle = this.boosted ? '#8B9BB0' : '#5d6e84';

    for (let lat = Math.ceil(b.getSouth() / step) * step; lat <= b.getNorth(); lat += step) {
      const y = Math.round(map.latLngToContainerPoint([lat, b.getWest()]).y) + 0.5;
      const major = Math.abs(lat / 1 - Math.round(lat / 1)) < 1e-6;
      g.strokeStyle = `rgba(35,48,66,${major ? lineA + 0.25 : lineA})`;
      g.beginPath();
      g.moveTo(0, y);
      g.lineTo(size.x, y);
      g.stroke();
      g.fillText(`${lat.toFixed(step < 0.5 ? 2 : 1)}°N`, 6, y - 3);
    }
    for (let lon = Math.ceil(b.getWest() / step) * step; lon <= b.getEast(); lon += step) {
      const x = Math.round(map.latLngToContainerPoint([b.getSouth(), lon]).x) + 0.5;
      const major = Math.abs(lon / 1 - Math.round(lon / 1)) < 1e-6;
      g.strokeStyle = `rgba(35,48,66,${major ? lineA + 0.25 : lineA})`;
      g.beginPath();
      g.moveTo(x, 0);
      g.lineTo(x, size.y);
      g.stroke();
      g.fillText(`${lon.toFixed(step < 0.5 ? 2 : 1)}°E`, x + 4, size.y - 6);
    }
  };
}
