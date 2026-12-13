export const VP_KMS = 6.0;
export const VS_KMS = 3.45;
export const SOURCE_DEPTH_KM = 15.0;

export function haversineKm(lat1: number, lon1: number, lat2: number, lon2: number): number {
  const r = 6371.0088;
  const rad = Math.PI / 180;
  const dp = (lat2 - lat1) * rad;
  const dl = (lon2 - lon1) * rad;
  const a = Math.sin(dp / 2) ** 2 + Math.cos(lat1 * rad) * Math.cos(lat2 * rad) * Math.sin(dl / 2) ** 2;
  return 2 * r * Math.asin(Math.sqrt(a));
}

/**
 * Surface radius of a wavefront that left a source at SOURCE_DEPTH_KM `elapsed` seconds ago.
 * The wave has travelled v*elapsed km through the crust (hypocentral distance); on the map the
 * circle's radius is the horizontal part: sqrt((v*t)^2 - depth^2), zero until it reaches the surface.
 */
export function surfaceRadiusKm(speedKms: number, elapsedS: number): number {
  const travelled = speedKms * elapsedS;
  if (!(travelled > SOURCE_DEPTH_KM)) return 0;
  return Math.sqrt(travelled * travelled - SOURCE_DEPTH_KM * SOURCE_DEPTH_KM);
}
