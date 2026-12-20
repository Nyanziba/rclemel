// IEEE-754 bit casts for Rcl.Cdr on the js target. Int64 crosses as BigInt (assumption to verify
// against the js target's boundary table before phase 4 relies on it).
const view = new DataView(new ArrayBuffer(8));
export function f64ToBits(x) { view.setFloat64(0, x, true); return view.getBigInt64(0, true); }
export function f64FromBits(bits) { view.setBigInt64(0, bits, true); return view.getFloat64(0, true); }
export function f32ToBits(x) { view.setFloat32(0, x, true); return view.getInt32(0, true); }
export function f32FromBits(bits) { view.setInt32(0, bits, true); return view.getFloat32(0, true); }
