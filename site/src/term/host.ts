// The browser's side of src/sys.blood: a terminal, a clock, a network and a shell. The program blocks in sys_wait, and
// JavaScript Promise Integration parks the whole WebAssembly stack there until something happens.
import { seed } from "./project"
import { run, type Change, type Disk } from "./shell"

export const EV = { stdin: 1, net: 2, proc: 4, resize: 8, quit: 16 }

export interface Terminal { write(data: Uint8Array | string): void; cols: number; rows: number }
interface Net { status: number; error: string; retry: number; chunks: Uint8Array[]; done: boolean; abort: AbortController }
interface Proc { out: Uint8Array; code: number }
type Jspi = typeof WebAssembly & { Suspending: new (f: Function) => WebAssembly.ImportValue; promising(f: Function): () => Promise<number> }

export const supported = () => typeof WebAssembly === "object" && "Suspending" in WebAssembly

// The gateway allows these from a page. The rest are for its logs.
const SENT = /^(authorization|content-type|x-title|ai-)/i
/** Unwinds the program when it asks to end. */
class Ended { constructor(readonly code: number) {} }

const enc = new TextEncoder(), dec = new TextDecoder()
/** The page's content policy lets it talk to nobody else. */
const GATEWAY = "ai-gateway.vercel.sh"

/** When the gateway refuses a key or an empty account, its answer lacks the header that lets a page read it, and `fetch` just fails.
 *  Its answer about credits has that header, so it tells why. */
async function refusal(url: string, headers: [string, string][]): Promise<{ status: number; body: string } | null> {
  const auth = headers.filter(([name]) => name.toLowerCase() === "authorization")
  if (!auth.length || !url.endsWith("/chat/completions")) return null
  try {
    const res = await fetch(url.replace(/chat\/completions$/, "credits"), { headers: auth, credentials: "omit", referrerPolicy: "no-referrer" })
    const body = await res.text()
    if (!res.ok) return { status: res.status, body }
    return Number(JSON.parse(body).balance) <= 0 ? { status: 402, body: '{"error":{"message":"add some at https://vercel.com/ai-gateway"}}' } : null
  } catch { return null }
}

export class Host {
  /** Every return from sys_wait: which events woke the program. 0 is a timer. */
  onWake: (events: number) => void = () => {}
  private memory!: WebAssembly.Memory
  private input: number[] = []
  private events = 0
  private resized = false
  private wake: (() => void) | null = null
  private nets = new Map<number, Net>()
  private procs = new Map<number, Proc>()
  private next = 1
  private disk: Disk = { files: new Map(), dirs: new Set() }
  private times = new Map<string, number>()
  private change: Change = { kind: 1, path: "", data: "" }

  constructor(private term: Terminal, private changes: Change[] = seed()) {}

  /** What was on the disk when the program ended, for the next one. */
  left?: Change[]
  private leave(): Change[] {
    const { files, dirs } = this.disk
    return [...[...dirs].map(path => ({ kind: 2, path, data: "" }) as Change), ...[...files].map(([path, data]) => ({ kind: 1, path, data, time: this.times.get(path) }) as Change)]
  }

  type(text: string) { this.input.push(...enc.encode(text)); this.raise(EV.stdin) }
  resize() { this.resized = true; this.raise(EV.resize) }
  quit() { this.raise(EV.quit) }

  private raise(bits: number) { this.events |= bits; this.wake?.() }

  /** Runs the program once and settles with its exit code. */
  async start(module: WebAssembly.Module): Promise<number> {
    const js = WebAssembly as Jspi
    const env = { ...this.imports(), sys_wait: new js.Suspending((ms: number) => this.wait(ms)) }
    const { exports } = await WebAssembly.instantiate(module, { env })
    this.memory = exports.memory as WebAssembly.Memory
    ;(exports.__wasm_call_ctors as (() => void) | undefined)?.()
    try { return await js.promising(exports.main as Function)() }
    catch (e) {
      if (!(e instanceof Ended)) throw e
      this.left = this.leave()
      return e.code
    }
  }

  private async wait(ms: number): Promise<number> {
    if (!this.events) await new Promise<void>(done => {
      const timer = ms < 0 ? 0 : setTimeout(done, ms)
      this.wake = () => { clearTimeout(timer); done() }
    })
    // Let the page paint and read keys, even when there is always more to do.
    else await new Promise<void>(done => { const c = new MessageChannel(); c.port1.onmessage = () => { c.port1.close(); done() }; c.port2.postMessage(0) })
    this.wake = null
    const events = this.events
    this.events = 0
    this.onWake(events)
    return events
  }

  private bytes(ptr: number, len: number) { return new Uint8Array(this.memory.buffer, ptr >>> 0, len >>> 0) }
  private text(ptr: number, len: number) { return dec.decode(this.bytes(ptr, len)) }
  /** Copies as much as fits and returns how much that was. */
  private put(data: Uint8Array | number[], ptr: number, cap: number) {
    const n = Math.min(data.length, cap >>> 0)
    this.bytes(ptr, n).set(data.slice(0, n))
    return n
  }

  /** After a resize the program clears the screen and redraws its last rows. Desktop terminals keep the cleared text in
   *  the scrollback. This one keeps it in view: only the rows about to be redrawn are erased. */
  private keep(text: string) {
    return text.replace(/\x1b\[2J\x1b\[H(\x1b\[\d+;1H)/, (_, row) => { this.resized = false; return row + "\x1b[J" })
  }

  private open(url: string, headers: string, body: string): number {
    const h = this.next++, net: Net = { status: 0, error: "", retry: 0, chunks: [], done: false, abort: new AbortController() }
    this.nets.set(h, net)
    const push = (chunk: Uint8Array) => { net.chunks.push(chunk); this.raise(EV.net) }
    const sent = headers.split("\n").filter(l => SENT.test(l)).map(l => { const i = l.indexOf(":"); return [l.slice(0, i), l.slice(i + 1).trim()] as [string, string] })
    const host = URL.canParse(url) ? new URL(url).host : url
    void (async () => {
      if (host !== GATEWAY) {
        await null
        net.error = `this page may only reach ${GATEWAY}, not ${host}`
        net.status = -1
      } else try {
        const res = await fetch(url, { method: body ? "POST" : "GET", headers: sent, body: body || undefined, signal: net.abort.signal, credentials: "omit", referrerPolicy: "no-referrer" })
        net.status = res.status
        net.retry = Number(res.headers.get("retry-after")) || 0
        this.raise(EV.net)
        const reader = res.body?.getReader()
        for (let r = await reader?.read(); r && !r.done; r = await reader!.read()) push(r.value)
      } catch (e) {
        const why = !net.status && !net.abort.signal.aborted ? await refusal(url, sent) : null
        if (why) { net.status = why.status; push(enc.encode(why.body)) }
        if (!net.status) net.status = -1
        if (!why) net.error = `this page could not reach ${host}: ${e instanceof Error ? e.message : e}`
      }
      net.done = true
      this.raise(EV.net)
    })()
    return h
  }

  private spawn(cmd: string, cwd: string): number {
    const h = this.next++, { out, code } = run(cmd, cwd, this.disk, this.changes)
    this.procs.set(h, { out: enc.encode(out), code })
    this.raise(EV.proc)
    return h
  }

  /** Every function of src/sys.blood; site/wasm/check.ts compares them with what the program asks for. */
  imports(): Record<string, WebAssembly.ImportValue> {
    const nets = this.nets, procs = this.procs
    return {
      sys_term_raw: () => 0,
      sys_term_cooked: () => {},
      sys_term_exit: (p: number, n: number, code: number) => { this.term.write(this.bytes(p, n).slice()); throw new Ended(code) },
      sys_term_size: () => (this.term.cols << 16) | this.term.rows,
      sys_is_tty: () => 1,
      sys_stdin_read: (p: number, cap: number) => {
        const n = this.put(this.input, p, cap)
        this.input.splice(0, n)
        if (this.input.length) this.raise(EV.stdin)
        return BigInt(n)
      },
      sys_stdout_write: (p: number, n: number) => { this.term.write(this.resized ? this.keep(this.text(p, n)) : this.bytes(p, n).slice()); return 0 },
      sys_now_ms: () => BigInt(Math.floor(performance.now()) + 1),
      sys_unix_ms: () => BigInt(Date.now()),
      sys_net_warm: () => {},
      sys_net_open: (u: number, ul: number, h: number, hl: number, b: number, bl: number) => this.open(this.text(u, ul), this.text(h, hl), this.text(b, bl)),
      sys_net_read: (h: number, p: number, cap: number) => {
        const net = nets.get(h), chunk = net?.chunks[0]
        if (!net || !chunk) return !net || net.done ? -1n : 0n
        const n = this.put(chunk, p, cap)
        if (n < chunk.length) net.chunks[0] = chunk.subarray(n); else net.chunks.shift()
        if (net.chunks.length || net.done) this.raise(EV.net)
        return BigInt(n)
      },
      sys_net_status: (h: number) => nets.get(h)?.status ?? -1,
      sys_net_retry_after: (h: number) => nets.get(h)?.retry ?? 0,
      sys_net_error: (h: number, p: number, cap: number) => BigInt(this.put(enc.encode(nets.get(h)?.error ?? ""), p, cap)),
      sys_net_close: (h: number) => { nets.get(h)?.abort.abort(); nets.delete(h) },
      sys_proc_spawn: (c: number, cl: number, d: number, dl: number) => this.spawn(this.text(c, cl), this.text(d, dl)),
      sys_proc_read: (h: number, p: number, cap: number) => {
        const proc = procs.get(h)
        if (!proc?.out.length) return -1n
        const n = this.put(proc.out, p, cap)
        proc.out = proc.out.subarray(n)
        this.raise(EV.proc)
        return BigInt(n)
      },
      sys_proc_exit: (h: number) => procs.get(h)?.code ?? 0,
      sys_proc_kill: () => {},
      sys_proc_close: (h: number) => { procs.delete(h) },

      // Not here, in the words the program knows: no other program, no sandbox, no copies of the project, no second window.
      sys_term_run: () => 127,
      sys_run: () => -2n,
      sys_proc_detach: () => -1,
      sys_proc_born: () => 0n,
      sys_proc_stop: () => -1,
      sys_proc_log: () => {},
      sys_fence_warm: () => {},
      sys_fence_ready: () => 0,
      sys_mcp_spawn: () => -1,
      sys_mcp_write: () => -1n,
      sys_mcp_read: () => -1n,
      sys_mcp_close: () => {},
      sys_mcp_watch: () => {},
      sys_clone: () => -1,
      sys_hold: () => -1,
      sys_let_go: () => {},
      sys_door: () => -1,
      sys_door_read: () => 0n,
      sys_door_answer: () => {},
      sys_wire_on: () => 0,
      sys_remove_run: () => {},
      sys_fleet_room: () => {},
      sys_grep_scan: () => -1,
      sys_file_cut: () => -1,
      sys_watch_quit: () => {},
      sys_question: () => {},
      sys_stdin_ready: () => 1,
      sys_pipe_open: () => {},
      sys_pipe_write: () => -1n,

      // The disk is in the program's memory (site/wasm/web.blood), which has the sys_file_ functions. These pass it on.
      sys_web_begin: () => { this.disk = { files: new Map(), dirs: new Set() }; this.times.clear() },
      sys_web_dir: (p: number, n: number) => { this.disk.dirs.add(this.text(p, n)) },
      sys_web_put: (p: number, n: number, d: number, dl: number, ms: bigint) => {
        const path = this.text(p, n)
        this.disk.files.set(path, this.text(d, dl))
        this.times.set(path, Number(ms))
      },
      sys_web_kind: () => { const c = this.changes.shift(); if (c) this.change = c; return c?.kind ?? 0 },
      sys_web_name: (p: number, cap: number) => BigInt(this.put(enc.encode(this.change.path), p, cap)),
      sys_web_data: (p: number, cap: number) => BigInt(this.put(enc.encode(this.change.data), p, cap)),
      sys_web_time: () => BigInt(this.change.time ?? Date.now()),
    }
  }
}
