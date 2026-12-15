import { useState } from 'react';
import { ChevronDown, ChevronUp, ShieldCheck, ShieldX } from 'lucide-react';
import type { TelemetryStore } from '../lib/store';
import type { VerifyResponse } from '../types/telemetry';
import { api, ApiError } from '../lib/api';
import { verifyChain, type ChainCheck } from '../lib/ledger';
import { shortHash } from '../lib/format';

interface Proof {
  at: string;
  server: VerifyResponse | null;
  serverError: string | null;
  browser: ChainCheck;
}

function eventTone(ev: string | undefined): string {
  switch (ev) {
    case 'ALERT_DISPATCHED': return 'text-crit';
    case 'QUORUM_LOCK': return 'text-warn';
    case 'TRIGGER': return 'text-p';
    case 'PROCESS_RECOVERY': return 'text-ok';
    case 'NOISE_REJECTED': return 'text-warn';
    default: return 'text-mute';
  }
}

export default function LedgerDrawer({ store, tick }: { store: TelemetryStore; tick: number }) {
  const [open, setOpen] = useState(false);
  const [proof, setProof] = useState<Proof | null>(null);
  const [busy, setBusy] = useState(false);
  void tick;

  const entries = store.ledgerEntries();
  const head = entries[entries.length - 1];
  const t0 = entries[0]?.ts_ns ?? 0;
  const rows = [...entries].reverse();

  const verify = async () => {
    setBusy(true);
    const snapshot = store.ledgerEntries();
    const [server, browser] = await Promise.all([
      api.verify().then(
        (v) => ({ v, err: null as string | null }),
        (e: unknown) => ({ v: null, err: e instanceof ApiError ? e.message : 'failed' }),
      ),
      verifyChain(snapshot),
    ]);
    setProof({ at: new Date().toLocaleTimeString(), server: server.v, serverError: server.err, browser });
    setBusy(false);
    setOpen(true);
  };

  const both = proof && proof.server?.valid && proof.browser.valid;
  const heads = proof && proof.server?.head_hash && proof.browser.headHash ? proof.server.head_hash === proof.browser.headHash : null;

  return (
    <section className="panel shrink-0 border-x-0 border-b-0" aria-label="Tamper-evident event ledger">
      <div className="flex h-10 items-center gap-4 px-4">
        <button type="button" onClick={() => setOpen((o) => !o)} className="flex items-center gap-2 text-left" aria-expanded={open}>
          {open ? <ChevronDown size={15} /> : <ChevronUp size={15} />}
          <span className="label !text-ink">SHA-256 event ledger</span>
        </button>
        <span className="num text-[11px] text-mute">{entries.length} entries held</span>
        <span className="num text-[11px] text-mute">head {shortHash(head?.hash)}</span>
        <span className={`num text-[11px] ${store.frame?.ledger_tail.chain_ok === false ? 'text-crit' : 'text-ok'}`}>
          target chain check: {store.frame ? (store.frame.ledger_tail.chain_ok ? 'ok' : 'BROKEN') : '—'}
        </span>
        {proof && (
          <span className={`num flex items-center gap-1 text-[11px] font-bold ${both ? 'text-ok' : 'text-crit'}`}>
            {both ? <ShieldCheck size={14} /> : <ShieldX size={14} />} {both ? 'VERIFIED' : 'NOT VERIFIED'} {proof.at}
          </span>
        )}
        <button
          type="button"
          onClick={() => void verify()}
          disabled={busy || entries.length === 0}
          className="ml-auto flex items-center gap-1.5 border border-p px-3 py-1 text-[12px] font-bold text-p hover:bg-p hover:text-night disabled:opacity-40"
        >
          <ShieldCheck size={14} /> Verify SHA-256 Chain
        </button>
      </div>

      {open && (
        <div className="flex h-[260px] border-t border-line">
          <div className="min-w-0 flex-1 overflow-y-auto">
            <table className="w-full border-collapse text-left">
              <thead className="sticky top-0 bg-panel">
                <tr className="label">
                  <th className="px-3 py-1 text-right font-semibold">Seq</th>
                  <th className="px-2 py-1 font-semibold">T+ (s)</th>
                  <th className="px-2 py-1 font-semibold">Event</th>
                  <th className="px-2 py-1 font-semibold">Summary</th>
                  <th className="px-2 py-1 font-semibold">Hash</th>
                  <th className="px-2 py-1 font-semibold">Prev</th>
                </tr>
              </thead>
              <tbody>
                {rows.map((e) => (
                  <tr key={e.seq_no} className="border-t border-line align-top">
                    <td className="num px-3 py-1 text-right">{e.seq_no}</td>
                    <td className="num px-2 py-1 text-mute">{((e.ts_ns - t0) / 1e9).toFixed(3)}</td>
                    <td className={`num px-2 py-1 text-[11px] font-semibold ${eventTone(e.event)}`}>{e.event ?? e.event_code}</td>
                    <td className="px-2 py-1">{e.summary}</td>
                    <td className="num px-2 py-1 text-[11px] text-mute" title={e.hash}>{shortHash(e.hash, 8)}</td>
                    <td className="num px-2 py-1 text-[11px] text-mute" title={e.prev_hash}>{shortHash(e.prev_hash, 8)}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>

          <aside className="w-[380px] shrink-0 overflow-y-auto border-l border-line p-3 text-[12px]" aria-live="polite">
            <div className="label mb-2">Verification proof</div>
            {!proof ? (
              <p className="text-mute">
                hash = SHA-256(prev_hash ‖ seq ‖ ts_ns ‖ event ‖ summary). Press the button to recompute every link twice, independently:
                in Python on the bridge host and in this browser with WebCrypto. Neither uses the C code that wrote the chain.
              </p>
            ) : (
              <div className="space-y-3">
                <Check
                  title="Bridge host · Python hashlib"
                  ok={!!proof.server?.valid}
                  lines={proof.server ? [
                    `${proof.server.checked_entries} entries, seq ${proof.server.first_seq_no}–${proof.server.last_seq_no}`,
                    proof.server.anchored_at_genesis ? 'anchored at genesis' : 'ring anchor (older entries overwritten)',
                    `head ${shortHash(proof.server.head_hash, 16)}`,
                    ...proof.server.problems,
                  ] : [proof.serverError ?? 'no answer']}
                />
                <Check
                  title="This browser · WebCrypto"
                  ok={proof.browser.valid}
                  lines={[
                    `${proof.browser.checked} entries`,
                    proof.browser.anchoredAtGenesis ? 'anchored at genesis' : 'ring anchor (older entries overwritten)',
                    `head ${shortHash(proof.browser.headHash, 16)}`,
                    ...proof.browser.problems,
                  ]}
                />
                {heads !== null && (
                  <div className={`num text-[11px] ${heads ? 'text-ok' : 'text-warn'}`}>
                    {heads ? 'Both heads are identical.' : 'Heads differ: the chain advanced between the two checks.'}
                  </div>
                )}
                {proof.server && (
                  <div className="num break-all text-[10px] text-mute">full head: {proof.server.head_hash}</div>
                )}
              </div>
            )}
          </aside>
        </div>
      )}
    </section>
  );
}

function Check({ title, ok, lines }: { title: string; ok: boolean; lines: string[] }) {
  return (
    <div className={`border-l-4 pl-2 ${ok ? 'border-ok' : 'border-crit'}`}>
      <div className={`flex items-center gap-1 font-bold ${ok ? 'text-ok' : 'text-crit'}`}>
        {ok ? <ShieldCheck size={14} /> : <ShieldX size={14} />} {ok ? 'VALID' : 'INVALID'}
      </div>
      <div className="text-mute">{title}</div>
      {lines.map((l, i) => <div key={i} className="num text-[11px]">{l}</div>)}
    </div>
  );
}
