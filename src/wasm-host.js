// The browser's host for a Pure step entry (src/wasm.c, `pure wasm ... --step ENTRY`): the counterpart of
// `pure run` and `pure serve`, and like them it knows no protocol and no DOM.  It hands the module one message
// at a time (the entry's `in`) and returns its `out`; the module keeps the entry's `state` between messages.
// What messages mean is the framework's (framework/ui.js).  A trap leaves the state as it was before the
// message, because the module only replaces it once the entry has returned.
const enc = new TextEncoder(), dec = new TextDecoder();
export async function load(url) {
  const res = fetch(url);
  let inst;
  try { inst = (await WebAssembly.instantiateStreaming(res, {})).instance; }
  catch (e) { inst = (await WebAssembly.instantiate(await (await fetch(url)).arrayBuffer(), {})).instance; } // served without application/wasm
  return host(inst.exports);
}
export function host(x) {
  return {
    exports: x,
    step(msg, now = Date.now()) { // now: the server's, for the first step of a server-rendered page
      x.pure_reset();
      const b = enc.encode(msg), p = Number(x.pure_in(BigInt(b.length)));
      new Uint8Array(x.memory.buffer, p + 8, b.length).set(b);
      const o = Number(x.pure_step(BigInt(p), BigInt(now)));
      const n = Number(new DataView(x.memory.buffer).getBigInt64(o, true)); // the memory may have grown: a fresh view
      return dec.decode(new Uint8Array(x.memory.buffer, o + 8, n));
    },
  };
}
