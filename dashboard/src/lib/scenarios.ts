import truth from '../../../data/scenarios/scenario_truth.json';

/** Scenario ids are fixed by the target (see SCENARIO_* in bhukampa_proto.h). */
export const SCENARIO_NAMES = ['gorkha', 'local', 'truck', 'quiet'] as const;
export type ScenarioName = (typeof SCENARIO_NAMES)[number];

export interface ScenarioTruth {
  lat: number;
  lon: number;
  mw: number;
}

interface TruthFile {
  scenarios: Record<string, { epicenter_lat?: number; epicenter_lon?: number; magnitude?: number }>;
}

const KEYS = ['gorkha_2015_m78', 'kathmandu_local_m62', 'truck_false_alarm', 'quiet_baseline'];

/** Ground truth of the SYNTHETIC scenario, straight from data/scenarios/scenario_truth.json. */
export function scenarioTruth(scenarioId: number | undefined): ScenarioTruth | null {
  if (scenarioId === undefined) return null;
  const t = (truth as TruthFile).scenarios[KEYS[scenarioId] ?? ''];
  if (!t || t.epicenter_lat === undefined || t.epicenter_lon === undefined || t.magnitude === undefined) return null;
  return { lat: t.epicenter_lat, lon: t.epicenter_lon, mw: t.magnitude };
}

export const SCENARIO_LABEL: Record<ScenarioName, string> = {
  gorkha: 'Gorkha 2015 M7.8',
  local: 'Kathmandu M6.2',
  truck: 'Truck False Alarm',
  quiet: 'Quiet',
};
