import type { LedgerEntry } from '../types/telemetry';

const GENESIS = '0'.repeat(64);
const HEX64 = /^[0-9a-f]{64}$/;

export interface ChainCheck {
  valid: boolean;
  checked: number;
  headHash: string | null;
  anchoredAtGenesis: boolean;
  problems: string[];
}

function toHex(buf: ArrayBuffer): string {
  return [...new Uint8Array(buf)].map((b) => b.toString(16).padStart(2, '0')).join('');
}

/**
 * hash = SHA256( prev_hash_hex[64 ASCII] || seq u64 LE || ts_ns u64 LE || event u32 LE || summary UTF-8 )
 * Same preimage as qnx/common/sha256.c and host/verify_ledger.py; this is a third, independent
 * implementation (WebCrypto) so the dashboard can check the chain without trusting the server.
 */
export async function entryHash(e: Pick<LedgerEntry, 'prev_hash' | 'seq_no' | 'ts_ns' | 'event_code' | 'summary'>): Promise<string> {
  const enc = new TextEncoder();
  const prev = enc.encode(e.prev_hash);
  const sum = enc.encode(e.summary);
  const buf = new ArrayBuffer(prev.length + 8 + 8 + 4 + sum.length);
  const view = new DataView(buf);
  const bytes = new Uint8Array(buf);
  bytes.set(prev, 0);
  let o = prev.length;
  view.setBigUint64(o, BigInt(e.seq_no), true);
  o += 8;
  view.setBigUint64(o, BigInt(e.ts_ns), true);
  o += 8;
  view.setUint32(o, e.event_code, true);
  o += 4;
  bytes.set(sum, o);
  return toHex(await crypto.subtle.digest('SHA-256', buf));
}

export async function verifyChain(entries: LedgerEntry[]): Promise<ChainCheck> {
  const res: ChainCheck = { valid: false, checked: 0, headHash: null, anchoredAtGenesis: false, problems: [] };
  let prev: LedgerEntry | null = null;
  for (const [i, e] of entries.entries()) {
    if (!HEX64.test(e.prev_hash) || !HEX64.test(e.hash)) {
      res.problems.push(`entry ${i + 1} (seq ${e.seq_no}): malformed hash`);
      break;
    }
    if (prev === null) {
      if (e.seq_no === 0) {
        res.anchoredAtGenesis = true;
        if (e.prev_hash !== GENESIS) res.problems.push('seq 0: prev_hash is not the genesis value');
      }
    } else {
      if (e.seq_no !== prev.seq_no + 1) res.problems.push(`seq ${e.seq_no}: gap after seq ${prev.seq_no}`);
      if (e.prev_hash !== prev.hash) res.problems.push(`seq ${e.seq_no}: prev_hash does not match previous entry`);
    }
    const calc = await entryHash(e);
    if (calc !== e.hash) res.problems.push(`seq ${e.seq_no}: HASH MISMATCH (stored ${e.hash.slice(0, 12)}…, recomputed ${calc.slice(0, 12)}…)`);
    res.checked = i + 1;
    res.headHash = e.hash;
    prev = e;
  }
  res.valid = res.problems.length === 0 && res.checked > 0;
  return res;
}
