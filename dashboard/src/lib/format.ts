export function fmt(n: number | null | undefined, digits = 1, dash = '—'): string {
  return typeof n === 'number' && Number.isFinite(n) ? n.toFixed(digits) : dash;
}

export function fmtUs(us: number | null | undefined): string {
  if (typeof us !== 'number' || !Number.isFinite(us)) return '—';
  return us >= 10000 ? `${(us / 1000).toFixed(1)} ms` : `${Math.round(us)} µs`;
}

export function fmtCoord(v: number, pos: string, neg: string, digits = 4): string {
  return `${Math.abs(v).toFixed(digits)}° ${v >= 0 ? pos : neg}`;
}

export function shortHash(h: string | null | undefined, n = 10): string {
  return h ? `${h.slice(0, n)}…${h.slice(-4)}` : '—';
}

/** Gravity in engineering units: milli-g below 1 g keeps small noise readable. */
export function fmtG(g: number): string {
  const a = Math.abs(g);
  if (!Number.isFinite(g)) return '—';
  if (a >= 1) return `${g.toFixed(2)} g`;
  if (a >= 0.001) return `${(g * 1000).toFixed(1)} mg`;
  return `${(g * 1000).toFixed(2)} mg`;
}
