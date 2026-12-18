// kivi.js - runs kivi.wasm and talks to it the way redis-cli talks to a server:
// it splits a typed line into arguments, sends it as RESP, and prints the RESP
// reply in redis-cli's format. Works in browsers and in Node (for the tests).
"use strict";
(function (root) {
  const enc = new TextEncoder();

  // The five WASI calls kivi's libc needs: the clock, random bytes for the
  // hash seed, and stderr for log_msg().
  function wasiImports(getMemory, log) {
    let errLine = "";
    const view = () => new DataView(getMemory().buffer);
    const bytes = () => new Uint8Array(getMemory().buffer);
    const nowNs = () =>
      BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e3)) * 1000n;
    return {
      clock_time_get(id, precision, out) {
        view().setBigUint64(out, nowNs(), true);
        return 0;
      },
      random_get(ptr, len) {
        const b = bytes().subarray(ptr, ptr + len);
        for (let i = 0; i < len; i += 65536) crypto.getRandomValues(b.subarray(i, i + 65536));
        return 0;
      },
      fd_write(fd, iovs, iovsLen, nwritten) {
        const v = view();
        let total = 0;
        for (let i = 0; i < iovsLen; i++) {
          const p = v.getUint32(iovs + i * 8, true);
          const n = v.getUint32(iovs + i * 8 + 4, true);
          errLine += new TextDecoder().decode(bytes().subarray(p, p + n));
          total += n;
        }
        let nl;
        while ((nl = errLine.indexOf("\n")) >= 0) {
          log(errLine.slice(0, nl));
          errLine = errLine.slice(nl + 1);
        }
        v.setUint32(nwritten, total, true);
        return 0;
      },
      fd_seek() { return 70; }, // ESPIPE: stderr is not seekable
      fd_close() { return 0; },
    };
  }

  // redis-cli's argument splitting (sdssplitargs): spaces separate arguments,
  // "double quotes" take \n \r \t \b \a \\ \" and \xHH escapes, 'single quotes'
  // only \'. Returns null for unbalanced quotes, as redis-cli does.
  function splitArgs(line) {
    const args = [];
    let i = 0;
    const n = line.length;
    const isHex = (c) => /[0-9a-fA-F]/.test(c);
    while (true) {
      while (i < n && /\s/.test(line[i])) i++;
      if (i >= n) return args;
      let cur = [];
      let inq = false, insq = false, done = false;
      const push = (s) => { for (const b of enc.encode(s)) cur.push(b); };
      while (!done) {
        const c = line[i];
        if (inq) {
          if (c === undefined) return null;
          if (c === "\\" && line[i + 1] === "x" && isHex(line[i + 2] || "") && isHex(line[i + 3] || "")) {
            cur.push(parseInt(line.substr(i + 2, 2), 16));
            i += 3;
          } else if (c === "\\" && i + 1 < n) {
            i++;
            const m = { n: "\n", r: "\r", t: "\t", b: "\b", a: "\x07" }[line[i]];
            push(m !== undefined ? m : line[i]);
          } else if (c === '"') {
            if (i + 1 < n && !/\s/.test(line[i + 1])) return null;
            done = true;
          } else push(c);
        } else if (insq) {
          if (c === undefined) return null;
          if (c === "\\" && line[i + 1] === "'") {
            i++;
            push("'");
          } else if (c === "'") {
            if (i + 1 < n && !/\s/.test(line[i + 1])) return null;
            done = true;
          } else push(c);
        } else {
          if (c === undefined || /\s/.test(c)) done = true;
          else if (c === '"') inq = true;
          else if (c === "'") insq = true;
          else push(c);
        }
        if (i < n) i++;
      }
      args.push(Uint8Array.from(cur));
    }
  }

  // Encode arguments as a RESP multibulk command, exactly what redis-cli sends.
  function encodeCommand(args) {
    const parts = [enc.encode(`*${args.length}\r\n`)];
    for (const a of args) parts.push(enc.encode(`$${a.length}\r\n`), a, enc.encode("\r\n"));
    const out = new Uint8Array(parts.reduce((s, p) => s + p.length, 0));
    let o = 0;
    for (const p of parts) { out.set(p, o); o += p.length; }
    return out;
  }

  // Decode one RESP2 reply. Returns [value, bytesUsed].
  function decodeReply(buf, pos = 0) {
    const lineEnd = () => {
      for (let i = pos; i + 1 < buf.length; i++) if (buf[i] === 13 && buf[i + 1] === 10) return i;
      throw new Error("incomplete reply");
    };
    const type = String.fromCharCode(buf[pos]);
    const end = lineEnd();
    const text = new TextDecoder().decode(buf.subarray(pos + 1, end));
    const start = pos;
    pos = end + 2;
    switch (type) {
      case "+": return [{ t: "status", v: text }, pos - start];
      case "-": return [{ t: "error", v: text }, pos - start];
      case ":": return [{ t: "int", v: text }, pos - start];
      case "$": {
        const len = parseInt(text, 10);
        if (len < 0) return [{ t: "nil" }, pos - start];
        const v = buf.slice(pos, pos + len);
        if (pos + len + 2 > buf.length) throw new Error("incomplete reply");
        pos += len + 2;
        return [{ t: "bulk", v }, pos - start];
      }
      case "*": {
        const count = parseInt(text, 10);
        if (count < 0) return [{ t: "nilarray" }, pos - start];
        const items = [];
        for (let k = 0; k < count; k++) {
          const [item, used] = decodeReply(buf, pos);
          items.push(item);
          pos += used;
        }
        return [{ t: "array", v: items }, pos - start];
      }
      default: throw new Error("bad reply type " + type);
    }
  }

  // redis-cli prints bulk strings with sdscatrepr(): printable ASCII as is,
  // everything else escaped.
  function repr(bytes) {
    let s = '"';
    for (const b of bytes) {
      if (b === 0x5c || b === 0x22) s += "\\" + String.fromCharCode(b);
      else if (b === 10) s += "\\n";
      else if (b === 13) s += "\\r";
      else if (b === 9) s += "\\t";
      else if (b === 7) s += "\\a";
      else if (b === 8) s += "\\b";
      else if (b >= 32 && b < 127) s += String.fromCharCode(b);
      else s += "\\x" + b.toString(16).padStart(2, "0");
    }
    return s + '"';
  }

  // redis-cli's TTY output format (cliFormatReplyTTY).
  function formatReply(r, raw) {
    switch (r.t) {
      case "status": return r.v;
      case "error": return "(error) " + r.v;
      case "int": return "(integer) " + r.v;
      case "nil": case "nilarray": return "(nil)";
      case "bulk": return raw ? new TextDecoder().decode(r.v) : repr(r.v);
      case "array": {
        if (r.v.length === 0) return "(empty array)";
        const w = String(r.v.length).length;
        const lines = [];
        r.v.forEach((item, i) => {
          const prefix = String(i + 1).padStart(w, " ") + ") ";
          const body = formatReply(item, false).split("\n");
          lines.push(prefix + body[0]);
          for (const l of body.slice(1)) lines.push(" ".repeat(prefix.length) + l);
        });
        return lines.join("\n");
      }
    }
    return "";
  }

  async function load(wasmBytes, log = () => {}) {
    let memory;
    const { instance } = await WebAssembly.instantiate(wasmBytes, {
      wasi_snapshot_preview1: wasiImports(() => memory, log),
    });
    const x = instance.exports;
    memory = x.memory;
    x._initialize();
    const mem = () => new Uint8Array(memory.buffer);
    const put = (bytes) => { const p = x.kivi_io(bytes.length); mem().set(bytes, p); };
    const take = (n) => mem().slice(x.kivi_io_ptr(), x.kivi_io_ptr() + n);

    const kivi = {
      // Start kivi, replaying an earlier AOF if given. Returns the number of
      // commands replayed (-1 if the log could not be replayed).
      init(aof) {
        if (aof && aof.length) { put(aof); return x.kivi_init(aof.length); }
        return x.kivi_init(0);
      },
      restart() { return x.kivi_restart(); },
      // Send raw bytes as if they arrived on the socket; returns reply bytes.
      send(bytes) { put(bytes); return take(x.kivi_exec(bytes.length)); },
      // flags: 1 = client asked to close (QUIT), 2 = SHUTDOWN.
      flags() { return x.kivi_flags(); },
      cron() { x.kivi_cron(); },
      aof() { return take(x.kivi_aof()); },
      stats() { return JSON.parse(new TextDecoder().decode(take(x.kivi_stats()))); },
      // Run one typed line the way redis-cli would. Returns
      // { args, request, reply, text, flags } or { error } for bad quoting.
      run(line) {
        const args = splitArgs(line);
        if (args === null) return { error: "Invalid argument(s)" };
        if (args.length === 0) return null;
        const request = encodeCommand(args);
        const reply = kivi.send(request);
        const flags = kivi.flags();
        let text = "";
        if (reply.length) {
          const name = new TextDecoder().decode(args[0]).toLowerCase();
          text = formatReply(decodeReply(reply)[0], name === "info");
        }
        return { args, request, reply, text, flags };
      },
    };
    return kivi;
  }

  const api = { load, splitArgs, encodeCommand, decodeReply, formatReply, repr };
  if (typeof module === "object" && module.exports) module.exports = api;
  else root.Kivi = api;
})(typeof globalThis !== "undefined" ? globalThis : this);
