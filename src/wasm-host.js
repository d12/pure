// The browser's host for a Pure step entry (src/wasm.c, `pure wasm ... --step ENTRY`): the counterpart of
// `pure run` and `pure serve`, and like them it knows no protocol and no DOM.  It hands the module one message
// at a time (the entry's `in`) and returns its `out` as bytes; the module keeps the entry's `state` between
// messages.  What messages mean is the framework's (framework/ui.js).  A trap leaves the state as it was before
// the message, because the module only replaces it once the entry has returned.
const enc = new TextEncoder();
export async function load(url) {
  const x = (await WebAssembly.instantiateStreaming(fetch(url)).catch(async () => // served without application/wasm
    WebAssembly.instantiate(await (await fetch(url)).arrayBuffer()))).instance.exports;
  return {
    step(msg, now = Date.now()) { // now: the server's, for the first step of a server-rendered page
      x.pure_reset();
      const b = enc.encode(msg), p = Number(x.pure_in(BigInt(b.length)));
      new Uint8Array(x.memory.buffer, p + 8, b.length).set(b);
      const o = Number(x.pure_step(BigInt(p), BigInt(now))), m = x.memory.buffer; // the memory may have grown: a fresh view
      return new Uint8Array(m, o + 8, new DataView(m).getUint32(o, true)); // read it before the next step, which reuses the arena
    },
  };
}
