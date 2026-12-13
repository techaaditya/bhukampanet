import type { BridgeStatus, ControlResponse, SyncResult, VerifyResponse } from '../types/telemetry';

export class ApiError extends Error {
  constructor(message: string, readonly status: number) {
    super(message);
  }
}

async function call<T>(method: 'GET' | 'POST', path: string): Promise<T> {
  let res: Response;
  try {
    res = await fetch(path, { method, headers: { Accept: 'application/json' } });
  } catch {
    throw new ApiError('bridge server unreachable', 0);
  }
  let body: unknown = null;
  try {
    body = await res.json();
  } catch {
    /* non-JSON error body */
  }
  if (!res.ok) {
    const b = body as { detail?: string; ack?: { message?: string } } | null;
    throw new ApiError(b?.ack?.message ?? b?.detail ?? `HTTP ${res.status}`, res.status);
  }
  return body as T;
}

export const api = {
  scenario: (name: 'gorkha' | 'local' | 'truck' | 'quiet') => call<ControlResponse>('POST', `/api/scenario/${name}`),
  reset: () => call<ControlResponse>('POST', '/api/reset'),
  storm: (on: boolean, mode: 'protected' | 'unprotected' = 'protected') =>
    call<ControlResponse>('POST', on ? `/api/storm/on?mode=${mode}` : '/api/storm/off'),
  kill: (target: 'quorumd' | 'detectd') => call<ControlResponse>('POST', `/api/fault/kill/${target}`),
  offline: () => call<{ offline: boolean }>('POST', '/api/network/offline'),
  online: () => call<SyncResult & { offline: boolean }>('POST', '/api/network/online'),
  verify: () => call<VerifyResponse>('GET', '/api/ledger/verify'),
  status: () => call<BridgeStatus>('GET', '/api/status'),
  reportUrl: '/api/report/html?download=1',
};
