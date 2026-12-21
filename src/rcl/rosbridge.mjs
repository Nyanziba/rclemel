// The rosbridge v2 side of `Rcl.Rosbridge` (JSON over the host's WebSocket: browsers, Node 22+).
//
// The same split as rcl_shim.c: a slot table, a synchronous data plane (`take` until empty), and one
// suspending call, `park`, with one wake protocol. Messages cross into Emela as JSON text; the
// conversion to and from CDR is Emela's (`Rcl.Json`). Statuses are rcl_shim.h's: 0 OK, 1 SHUTDOWN,
// 2 ERROR.

const OK = 0;
const SHUTDOWN = 1;
const ERROR = 2;

const PUBLISHER = 0;
const SUBSCRIPTION = 1;
const SERVICE = 2;
const CLIENT = 3;

const bridges = new Set();

// Resolves when the socket is open, or with the bridge in the error state when it cannot be. A
// shutdown while connecting resolves it shut down; an abandoned connect closes the socket.
export function connect(url, signal) {
  return new Promise((resolve) => {
    const b = {
      ws: null,
      state: "connecting",
      error: "",
      nextNode: 1,
      nodes: new Map(),
      nextSlot: 1,
      slots: new Map(),
      shutdownWaiters: new Set(),
    };
    let ws;
    try {
      ws = new WebSocket(url);
    } catch (e) {
      b.state = "closed";
      b.error = `cannot open ${url}: ${e.message}`;
      resolve(b);
      return;
    }
    b.ws = ws;
    b.settle = () => resolve(b);
    bridges.add(b);
    signal?.addEventListener("abort", () => {
      if (b.state === "connecting") shutdown(b);
    });
    ws.onopen = () => {
      if (b.state !== "connecting") return;
      b.state = "open";
      resolve(b);
    };
    ws.onmessage = (ev) => route(b, ev.data);
    ws.onerror = () => {
      if (b.state !== "connecting") return;
      b.state = "closed";
      bridges.delete(b);
      b.error = `cannot connect to ${url}`;
      resolve(b);
    };
    ws.onclose = (ev) => {
      if (b.state === "connecting") {
        b.state = "closed";
        bridges.delete(b);
        b.error = `cannot connect to ${url}`;
        resolve(b);
        return;
      }
      if (b.state === "open") {
        b.state = "closed";
        b.error = `rosbridge closed the connection (code ${ev.code})`;
      }
      bridges.delete(b);
      wakeEverything(b);
    };
  });
}

export function connectError(b) {
  return b.state === "closed" ? b.error : "";
}

export function lastError(b) {
  return b.error;
}

// Requests shutdown of every open bridge: what Ctrl-C is to a native node (the page's Stop button).
export function shutdownAll() {
  for (const b of [...bridges]) shutdown(b);
}

export function shutdown(b) {
  if (b.state === "shutdown") return;
  const was = b.state;
  b.state = "shutdown";
  bridges.delete(b);
  if (was === "open" || was === "connecting") b.ws.close();
  if (was === "connecting") b.settle();
  wakeEverything(b);
}

export function isShutdown(b) {
  return b.state === "shutdown";
}

export function parkShutdown(b, signal) {
  if (b.state !== "open") return OK;
  return new Promise((resolve) => {
    b.shutdownWaiters.add(resolve);
    signal.addEventListener("abort", () => b.shutdownWaiters.delete(resolve));
  });
}

// Shutdown before release closes the socket; release after shutdown does nothing more.
export function close(b) {
  shutdown(b);
}

export function status(b) {
  if (b.state === "open") return OK;
  return b.state === "shutdown" ? SHUTDOWN : ERROR;
}

function send(b, frame) {
  b.ws.send(JSON.stringify(frame));
}

// ---- Nodes and entities ----

export function nodeOpen(b, name, namespace) {
  const id = b.nextNode++;
  b.nodes.set(id, { name, namespace });
  return BigInt(id);
}

export function nodeName(b, node) {
  return b.nodes.get(Number(node))?.name ?? "";
}

export function nodeNamespace(b, node) {
  return b.nodes.get(Number(node))?.namespace ?? "/";
}

export function nodeClose(b, node) {
  for (const [id, s] of b.slots) if (s.node === node) slotClose(b, BigInt(id));
  b.nodes.delete(Number(node));
}

// Returns the slot, or 0 with `lastError` set.
export function entityOpen(b, node, kind, name, type, depth, latch) {
  const st = status(b);
  if (st !== OK) return 0n;
  if (kind === SERVICE && [...b.slots.values()].some((o) => o.kind === SERVICE && o.name === name)) {
    b.error = `${name} is already served on this rosbridge connection`;
    return 0n;
  }
  const id = b.nextSlot++;
  const s = { node, kind, name, type, depth, waiters: new Set(), inbox: [], seq: 0, responses: new Map() };
  const rid = `rclemel:${id}`;
  if (kind === PUBLISHER) send(b, { op: "advertise", id: rid, topic: name, type, latch, queue_size: depth });
  if (kind === SUBSCRIPTION) send(b, { op: "subscribe", id: rid, topic: name, type, queue_length: depth });
  if (kind === SERVICE) send(b, { op: "advertise_service", service: name, type });
  b.slots.set(id, s);
  return BigInt(id);
}

export function timerOpen(b, node, periodMs) {
  if (status(b) !== OK) return 0n;
  const id = b.nextSlot++;
  const period = Math.max(1, Number(periodMs));
  b.slots.set(id, { node, kind: "timer", waiters: new Set(), period, due: Date.now() + period, canceled: false, expected: 0, actual: 0 });
  return BigInt(id);
}

// A guard condition: `guardTrigger` sets it and wakes its waiter, `guardTake` clears it.
export function guardOpen(b, node) {
  if (status(b) !== OK) return 0n;
  const id = b.nextSlot++;
  b.slots.set(id, { node, kind: "guard", waiters: new Set(), triggered: false });
  return BigInt(id);
}

export function guardTrigger(b, slot) {
  const st = status(b);
  if (st !== OK) return st;
  const s = slotOf(b, slot);
  if (!s) return ERROR;
  s.triggered = true;
  wake(s, OK);
  return OK;
}

// 1 if the guard was triggered (and clears it), 0 if not, -1 on failure (`takeStatus`).
export function guardTake(b, slot) {
  b.taken = status(b);
  if (b.taken !== OK) return -1;
  const s = slotOf(b, slot);
  if (!s) {
    b.taken = ERROR;
    return -1;
  }
  const was = s.triggered;
  s.triggered = false;
  return was ? 1 : 0;
}

export function slotClose(b, slot) {
  const id = Number(slot);
  const s = b.slots.get(id);
  if (!s) return;
  b.slots.delete(id);
  if (b.state === "open") {
    const rid = `rclemel:${id}`;
    if (s.kind === PUBLISHER) send(b, { op: "unadvertise", id: rid, topic: s.name });
    if (s.kind === SUBSCRIPTION) send(b, { op: "unsubscribe", id: rid, topic: s.name });
    if (s.kind === SERVICE) send(b, { op: "unadvertise_service", service: s.name });
  }
  wake(s, SHUTDOWN);
}

export function slotType(b, slot) {
  return b.slots.get(Number(slot))?.type ?? "";
}

function slotOf(b, slot) {
  const s = b.slots.get(Number(slot));
  if (!s) b.error = "stale entity handle";
  return s;
}

// ---- Data plane: never waits ----

export function publish(b, slot, json) {
  const st = status(b);
  if (st !== OK) return st;
  const s = slotOf(b, slot);
  if (!s) return ERROR;
  b.ws.send(`{"op":"publish","topic":${JSON.stringify(s.name)},"msg":${json}}`);
  return OK;
}

// The next message of a subscription as JSON text; "" when there is none or on failure (`takeStatus`).
export function take(b, slot) {
  b.taken = status(b);
  if (b.taken !== OK) return "";
  const s = slotOf(b, slot);
  if (!s) {
    b.taken = ERROR;
    return "";
  }
  return s.inbox.length ? s.inbox.shift() : "";
}

export function takeStatus(b) {
  return b.taken;
}

// The next request of a service as `[id, args]` JSON text; "" as for `take`.
export function takeRequest(b, slot) {
  return take(b, slot);
}

export function sendResponse(b, slot, id, json) {
  const st = status(b);
  if (st !== OK) return st;
  const s = slotOf(b, slot);
  if (!s) return ERROR;
  b.ws.send(`{"op":"service_response","id":${JSON.stringify(id)},"service":${JSON.stringify(s.name)},"values":${json},"result":true}`);
  return OK;
}

// Sends a request and returns its sequence number, or -1 with `lastError` set.
export function sendRequest(b, slot, json) {
  const st = status(b);
  if (st !== OK) {
    b.taken = st;
    return -1n;
  }
  const s = slotOf(b, slot);
  if (!s) {
    b.taken = ERROR;
    return -1n;
  }
  const seq = ++s.seq;
  const id = `rclemel:${Number(slot)}:${seq}`;
  b.ws.send(`{"op":"call_service","id":${JSON.stringify(id)},"service":${JSON.stringify(s.name)},"type":${JSON.stringify(s.type)},"args":${json}}`);
  return BigInt(seq);
}

// The response to call `seq` as `[ok, values]` JSON text: values is the response, or rosbridge's
// error text when ok is false. "" as for `take`. A response nobody takes (an abandoned call) is
// dropped when its slot closes.
export function takeResponse(b, slot, seq) {
  b.taken = status(b);
  if (b.taken !== OK) return "";
  const s = slotOf(b, slot);
  if (!s) {
    b.taken = ERROR;
    return "";
  }
  const key = Number(seq);
  const r = s.responses.get(key);
  if (r === undefined) return "";
  s.responses.delete(key);
  return r;
}

// Calls the timer if it is due: returns when it was due, in ms, or -1. Periods missed while nobody
// waited are skipped, as in rcl.
export function timerFire(b, slot) {
  b.taken = status(b);
  if (b.taken !== OK) return -1n;
  const s = slotOf(b, slot);
  if (!s) {
    b.taken = ERROR;
    return -1n;
  }
  const now = Date.now();
  if (s.canceled || now < s.due) return -1n;
  s.expected = s.due;
  s.actual = now;
  s.due += s.period * Math.max(1, Math.ceil((now - s.due + 1) / s.period));
  return BigInt(s.expected);
}

export function timerActual(b, slot) {
  return BigInt(b.slots.get(Number(slot))?.actual ?? 0);
}

export function timerCancel(b, slot) {
  const s = b.slots.get(Number(slot));
  if (s) s.canceled = true;
}

export function timerReset(b, slot) {
  const s = b.slots.get(Number(slot));
  if (!s) return;
  s.canceled = false;
  s.due = Date.now() + s.period;
  wake(s, OK);
}

// ---- The one wait ----

// Resolves with OK when the slot may have something for `key` (spurious wake-ups allowed), SHUTDOWN
// when the bridge shuts down or the slot is closed, ERROR when the connection is lost.
export function park(b, slot, key, signal) {
  const st = status(b);
  if (st !== OK) return st;
  const s = b.slots.get(Number(slot));
  if (!s) return SHUTDOWN;
  if (ready(s, Number(key))) return OK;
  return new Promise((resolve) => {
    const w = { key: Number(key), resolve, timer: null };
    if (s.kind === "timer" && !s.canceled) w.timer = setTimeout(() => settle(s, w, OK), Math.max(0, s.due - Date.now()));
    s.waiters.add(w);
    signal.addEventListener("abort", () => {
      clearTimeout(w.timer);
      s.waiters.delete(w);
    });
  });
}

function ready(s, key) {
  if (s.kind === "timer") return !s.canceled && Date.now() >= s.due;
  if (s.kind === "guard") return s.triggered;
  if (s.kind === CLIENT) return s.responses.has(key);
  return s.inbox.length > 0;
}

function settle(s, w, st) {
  clearTimeout(w.timer);
  s.waiters.delete(w);
  w.resolve(st);
}

function wake(s, st) {
  for (const w of [...s.waiters]) settle(s, w, st);
}

function wakeEverything(b) {
  const st = status(b);
  for (const s of b.slots.values()) wake(s, st);
  for (const r of b.shutdownWaiters) r(OK);
  b.shutdownWaiters.clear();
}

// ---- Incoming frames ----

function route(b, data) {
  if (typeof data !== "string") return;
  let m;
  try {
    m = JSON.parse(data, exactNumbers);
  } catch (e) {
    console.warn(`rclemel: dropped a rosbridge frame that does not parse (${e.message})`);
    return;
  }
  if (m.op === "publish") {
    const text = JSON.stringify(m.msg);
    for (const s of b.slots.values()) {
      if (s.kind !== SUBSCRIPTION || s.name !== m.topic) continue;
      s.inbox.push(text);
      if (s.depth > 0 && s.inbox.length > s.depth) s.inbox.shift();
      wake(s, OK);
    }
  } else if (m.op === "call_service") {
    for (const s of b.slots.values()) {
      if (s.kind !== SERVICE || s.name !== m.service) continue;
      s.inbox.push(JSON.stringify([m.id, m.args ?? {}]));
      wake(s, OK);
      break;
    }
  } else if (m.op === "service_response") {
    const parts = String(m.id ?? "").split(":");
    if (parts[0] !== "rclemel" || parts.length !== 3) return;
    const s = b.slots.get(Number(parts[1]));
    if (!s || s.kind !== CLIENT) return;
    s.responses.set(Number(parts[2]), JSON.stringify([m.result === true, m.values ?? null]));
    wake(s, OK);
  } else if (m.op === "status" && m.level === "error") {
    b.error = String(m.msg);
    console.warn(`rclemel: rosbridge: ${b.error}`);
  }
}

// Keeps integers beyond 2^53 (int64, uint64 fields) as their digits when the frame is written back
// out as text for Emela, whose JSON numbers are exact.
function exactNumbers(_key, value, context) {
  if (typeof value === "number" && !Number.isSafeInteger(value) && context?.source && JSON.rawJSON && /^-?\d+$/.test(context.source)) {
    return JSON.rawJSON(context.source);
  }
  return value;
}
