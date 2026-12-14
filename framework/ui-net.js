// Uploads and WebSockets for framework/ui.js, imported by ui-x.js on the first such effect.  net(send, files) gets
// ui.js's send and ui-x.js's held files and returns the effect runner.
export function net(send, files) {
  const xhrs = new Map(), socks = new Map();
  // WebSockets (ui.fx socket): each named by its tag, opened again after a drop with a growing delay (1 s doubling to
  // 30 s, back to 1 s once one stays open); every open is an "open" event, on which the app resumes what it follows
  function sock(tag, url) {
    const o = { url, wait: 1000 }, href = new URL(url, location.href);
    href.protocol = href.protocol.replace("http", "ws");
    const connect = () => {
      const ws = o.ws = new WebSocket(href); let opened = 0;
      ws.onopen = () => { opened = Date.now(); send(tag, "open", ""); };
      ws.onmessage = e => { if (typeof e.data == "string") send(tag, "message", e.data); };
      ws.onclose = e => { if (o.done || o.ws != ws) return; if (opened && Date.now() - opened > 1e4) o.wait = 1000; send(tag, "closed", e.code + "");
        o.timer = setTimeout(connect, o.wait); o.wait = Math.min(o.wait * 2, 3e4); };
    };
    o.stop = () => { o.done = 1; clearTimeout(o.timer); o.ws?.close(1000); };
    connect(); return o;
  }
  return f => {
    const [k, a, b] = f, o = socks.get(a);
    switch (k) {
      case "upload": { // XMLHttpRequest, not fetch: only it reports upload progress
        const [, , , method, url, id, name] = f, file = files.get(id);
        if (!file) { send(a, 0, ""); break; }
        const x = new XMLHttpRequest(); let pct = -1; xhrs.set(a, x); x.open(method, url);
        if (b) x.upload.onprogress = e => { const p = e.total ? Math.floor(e.loaded * 100 / e.total) : 0; if (p != pct) { pct = p; send(b, e.loaded, e.total + ""); } };
        x.onload = () => { xhrs.delete(a); send(a, x.status, x.responseText); };
        x.onerror = x.onabort = () => { xhrs.delete(a); send(a, 0, ""); };
        if (name) { const d = new FormData(); d.append(name, file, file.name); x.send(d); }
        else { if (file.type) x.setRequestHeader("content-type", file.type); x.send(file); } // a direct upload: the file is the body
        break;
      }
      case "abort": xhrs.get(a)?.abort(); break;
      case "socket": if (o?.url == b) break; o?.stop(); socks.set(a, sock(a, b)); break;
      case "say": if (o?.ws.readyState == 1) o.ws.send(b); break;
      case "hangup": if (o) { o.stop(); socks.delete(a); }
    }
  };
}
