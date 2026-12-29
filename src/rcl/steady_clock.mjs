// The monotonic clock for Rcl.Timing. Int64 crosses as BigInt, as in cdr_float.mjs.
export function steadyNs() { return process.hrtime.bigint(); }
