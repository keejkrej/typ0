// Adapts a copy of the program's sources to the browser. usage: bun adapt.ts SRC_FOLDER
// Every change names the text it replaces and stops the build when that text is not there exactly once.
const src = Bun.argv[2]!
const read = (name: string) => Bun.file(`${src}/${name}`).text()

async function patch(name: string, from: string, to: string) {
  const text = await read(name)
  if (text.split(from).length !== 2) throw Error(`${name}: expected one ${JSON.stringify(from)}`)
  await Bun.write(`${src}/${name}`, text.replace(from, () => to))
}

/** Gives a function that a page never needs another body. Its signature stays as the program has it. */
async function stub(name: string, fn: string, code: string) {
  const lines = (await read(name)).split("\n")
  const from = lines.findIndex(l => l.startsWith(`${fn}(`)), open = lines.findIndex((l, i) => i >= from && l.endsWith("{"))
  const end = lines.findIndex((l, i) => i > open && l === "}")
  if (from < 0 || lines.filter(l => l.startsWith(`${fn}(`)).length !== 1 || open > from + 1 || end < 0) throw Error(`${name}: expected one ${fn} with a body of its own lines`)
  await Bun.write(`${src}/${name}`, [...lines.slice(0, open + 1), code, ...lines.slice(end)].join("\n"))
}

// C becomes a service whose layer forwards to JavaScript, except for the functions that app.web has.
const own = new Set([...(await read("web.blood")).matchAll(/^pub fn (\w+)/gm)].map(m => m[1]))
const [head, rest] = (await read("sys.blood")).split("pub extern service C {") as [string, string]
const body = rest.slice(0, rest.lastIndexOf("}"))
const extra = `
    fn web_begin() = "sys_web_begin";
    fn web_dir(path: [u8]) = "sys_web_dir";
    fn web_put(path: [u8], data: [u8], ms: u64) = "sys_web_put";
    fn web_kind() -> i32 = "sys_web_kind";
    fn web_name(mut out: [u8]) -> i64 = "sys_web_name";
    fn web_data(mut out: [u8]) -> i64 = "sys_web_data";
    fn web_time() -> u64 = "sys_web_time";
`
const ops = ["    fn touched(command: str, cwd: str) -> Vec<str>;"], layer = ["    fn touched(command: str, cwd: str) -> Vec<str> { app.web.touched(command, cwd) }"]
for (const [, name, args, ret = ""] of body.matchAll(/^    fn (\w+)\((.*?)\)( -> \w+)? = /gm)) {
  const pass = args!.split(",").filter(a => a.trim()).map(a => a.split(":")[0]!.trim()).join(", ")
  ops.push(`    fn ${name}(${args})${ret};`)
  layer.push(`    fn ${name}(${args})${ret} { ${own.has(name!) ? "app.web." : "app.sys.J."}${name}(${pass}) }`)
}
await Bun.write(`${src}/sys.blood`, `${head}pub extern service J {${body}${extra}}

pub service C {
${ops.join("\n")}
}

pub layer Web: C needs { app.sys.J, std.sys.Fs } {
${layer.join("\n")}
}
`)

// Only the terminal interface: the other commands need a shell to be typed in.
await stub("main.blood", "pub fn main", `
    let env: std.sys.EnvMap = std.sys.EnvMap.from([("HOME", "/home/you"), ("PWD", app.web.PROJECT), ("SHELL", "/bin/sh"), ("COLORTERM", "truecolor"), ("COLORFGBG", "15;0")]) ?? std.sys.EnvMap.empty()
    provide { std.sys.MemFs, std.sys.Env.Fixed(move env), std.sys.Stdio.Null, app.sys.J, app.sys.Web } {
        app.web.seed()
        app.tui.run(app.cli.Args {}, app.config.load(), app.web.PROJECT)
    }`)
await patch("config.blood", "make_dir_all(path[0..i])", "make_dir_all(path[0..i].clone())")
await patch("images.blood", "create_dir_mode(dir[0..dir.len() - 7], 448)", "create_dir_mode(dir[0..dir.len() - 7].clone(), 448)")

// The disk in memory keeps no times of its own, and sessions are listed by theirs. A session is opened again from the next start.
await patch("session.blood", "    append_locked(dir, id, cwd, msgs, lead)\n}", `    append_locked(dir, id, cwd, msgs, lead) && app.sys.C.file_date(std.path.join(dir, file_name(id)), app.sys.C.unix_ms() * 1_000_000) == 0
}`)
await patch("tui.blood", "${app.NAME} --resume ", "/resume ")

// Visitors come to look around: the key is asked for with the first prompt, which waits for it.
await patch("tui.blood", "        if ui.a.cfg.key.is_empty() && !args.pick { let _ = app_ready(mut ui) }\n", "")
// The page is the terminal, so its ground follows the theme: text, background and cursor, for the handler in Try.tsx.
await Bun.write(`${src}/theme.blood`, `${await read("theme.blood")}
pub fn ground(i: u64) -> str {
    if i == 0 { return "\\x1b]10;#e3e1dd;#0c0c0c;#dc1f3a\\x07" }
    let out = "\\x1b]10"
    for color in [1u64, 0, 3] {
        out.push(";#")
        for k in 0..3 { out.push(std.text.fmt_hex_u64(PALETTES[(i - 1) * SIZE + color * 3 + k].to_u64(), 2)) }
    }
    out.push("\\x07")
    out
}
`)
await patch("tui.blood", "    theme: u64 = 0\n", "    theme: u64 = 0\n    ground: Option<u64> = .None\n")
await patch("tui.blood", "    let themed = !ui.colors || ui.theme != 0\n", `    if ui.ground != .Some(ui.theme) {
        ui.ground = .Some(ui.theme)
        let _ = app.sys.C.stdout_write(app.theme.ground(ui.theme))
    }
    let themed = !ui.colors || ui.theme != 0
`)
// The terminal of the page has 20 rows: fewer names, so that the sample of a theme has room above them.
await patch("tui.blood", '"theme", move items, "", 12, MENU_THEME', '"theme", move items, "", if ui.scr.rows >= 34 { 12 } else { 4 }, MENU_THEME')
await patch("tui.blood", "ui.menu_kind == MENU_THEME && ui.scr.rows >= 34", "ui.menu_kind == MENU_THEME && ui.scr.rows >= 20")

// What a page cannot do says so in one sentence, and takes its code along.
const no = (what: string) => `${what}. Install typ0 to have it on your machine.`
const failed = (what: string, label: string) => `app.types.ToolResult { ok: false, output: "${what}", act: .Other, label: "${label}" }`
await patch("providers.blood", "save one, set AI_GATEWAY_API_KEY, or choose a model of your own server with /model.", "save one: https://vercel.com/ai-gateway makes them.")
// One provider: the list says where the others are, every other name, address or key is turned down before anything is sent or saved, and no
// request can go to another server.
await stub("login.blood", "pub fn items", `    [
        app.menu.Item { name: app.providers.title(""), about: "the models of all vendors with one key", tail: if c.key.is_empty() { "" } else { "connected" } },
        app.menu.Item { name: "Others, not on this page", about: "OpenAI, Anthropic, ChatGPT plans, Ollama, your own server", value: "openai" },
    ]`)
await patch("tui.blood", "    let name = whose.name\n    app_ask_key(mut ui, whose.clone())\n", `    if !whose.name.is_empty() || !whose.base.is_empty() {
        app_notice_block(mut ui, app.web.ONLY, true)
        ui.secret.set("")
        return
    }
    let name = whose.name
    app_ask_key(mut ui, whose.clone())
`)
await patch("tui.blood", "esc not now\", 14, MENU_LOGIN", "esc not now\", 2, MENU_LOGIN")
await patch("tui.blood", "    ui.whose = whose\n", "    ui.whose = app.login.Account {}\n")
await patch("tui.blood", "if rest == app.chatgpt.NAME {\n                ui.check = app.login.leave()", "if !rest.is_empty() {\n                app_notice_block(mut ui, app.web.ONLY, true)")
await patch("commands.blood", "connect a provider: OpenAI, Anthropic, Ollama, your own server", "connect the Vercel AI Gateway")
await stub("providers.blood", "pub fn server", "    Route { name: name.clone(), problem: app.web.ONLY }")
await stub("providers.blood", "pub fn names", "    []")
await stub("providers.blood", "pub fn Route.open", "    app.net.open(url, headers, body)")
await stub("chatgpt.blood", "pub fn server", "    app.providers.Route { name: NAME, problem: app.web.ONLY }")
await stub("chatgpt.blood", "pub fn sign_in", "    SignIn {}")
await stub("chatgpt.blood", "pub fn SignIn.poll", "    .None")
await stub("net.blood", "priv fn Call.renew", "    true")
await stub("responses.blood", "pub fn body", "")
await stub("responses.blood", "pub fn event", "")
await patch("prompt.blood", '.Wasm => "Wasm"', '.Wasm => "none, this is a web page. Commands run in a small sh with ls, cat, head, tail, wc, sort, grep, find, echo, mkdir, touch, rm, cp and mv; no other program is there, and fetch reaches no site"')
await stub("tui.blood", "priv fn app_aside", `    app_notice_block(mut ui, if line == "doctor" { "${no("/doctor looks at a machine, its programs and its network, and this is a web page. /status and /credits work here")}" } else { "${no("/race needs copies of the project and real tests, which this page does not have")}" }, true)`)
await stub("tui.blood", "priv fn app_edit_outside", `    app_notice_block(mut ui, "${no("This page has no editor to open")}", true)`)
await stub("tui.blood", "priv fn app_start_clip", `    app_flash_note(mut ui, "This page cannot send pictures", now)
    ui.paint_dirty = true`)
await stub("tui.blood", "priv fn app_start_diff", `    let rows = app.web.diff(ui.scr.cols)
    if rows.is_empty() { app_notice_block(mut ui, "No changes", false) } else { app_commit_block(mut ui, rows) }`)
await stub("agent.blood", "priv fn agent_start_mcp", `    agent_record_result(mut a, pos, mut ${failed("This page has no MCP servers", "No MCP servers")}, mut out)`)
await stub("agent.blood", "priv fn agent_poll_mcp", "")
await stub("mcp.blood", "pub fn Hub.new", "    Hub { cwd: cwd.clone() }")
await stub("detached.blood", "pub fn start", `    result(false, "nothing goes on after this page: start the job without detach")`)
await stub("detached.blood", "pub fn running", "    []")
await stub("detached.blood", "pub fn call", "    .None")
await stub("sandbox.blood", "pub fn fence", `    ""`)
await stub("sandbox.blood", "pub fn note", `    ""`)
await stub("sandbox.blood", "pub fn warning", `    ""`)
await patch("sandbox.blood", "not available on this system: commands run as you", "not needed here: commands see nothing but the files of this page")
await stub("snapshot.blood", "pub fn Watch.before", "")
await stub("snapshot.blood", "pub fn Watch.after", "")
await patch("checkpoint.blood", "keep(app.shell.paths(command, std.sys.Fs.resolve(cwd) ?? cwd), NAMED_BYTES)", "keep(app.sys.C.touched(command, cwd), NAMED_BYTES)")
await stub("images.blood", "pub fn of_bytes", `    .Err("this page cannot send pictures")`)
await stub("images.blood", "pub fn attach", `    .Err("This page cannot send pictures")`)
await stub("images.blood", "pub fn mentions", "    text.clone()")
await stub("images.blood", "pub fn Prep.start", "    false")
await stub("images.blood", "pub fn Prep.poll", "    true")
await stub("images.blood", "pub fn push_parts", "")
await stub("images.blood", "pub fn from_json", "    []")
await stub("skills.blood", "pub fn index", `    ""`)
await stub("skills.blood", "pub fn items", "    []")
await stub("skills.blood", "pub fn load", `    ${failed("This page has no skills", "No skills")}`)
await stub("skills.blood", "pub fn schema", `    ""`)
