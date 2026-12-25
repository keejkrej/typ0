<p align="center">
  <a href="https://typ0.sh"><img src=".github/assets/og.png" alt="typ0: a tiny coding agent written in Blood" width="100%"></a>
</p>

typ0 is a coding agent for your terminal. It reads your project, edits files, runs commands and checks its work. The packed macOS and Linux builds fit in one file under 300 KB. It is written in [Blood](https://blood-lang.org), with a little C where it talks to the system.

## Install

```sh
curl -fsSL https://typ0.sh/install.sh | sh
```

For macOS 15 or later (Apple silicon) and Linux (x86_64 and arm64, with glibc and libcurl). `typ0 upgrade` brings the next release. Or [try it in your browser](https://typ0.sh) first.

### Windows x64

Download the `typ0-windows-x86_64` artifact from a successful [Windows x64 workflow](.github/workflows/windows.yml) run and extract `typ0.exe` to a folder on your PATH. Install [Git for Windows](https://gitforwindows.org/) for shell commands, including `doctor`. The executable runs natively without WSL.

```powershell
typ0.exe --version
typ0.exe doctor
typ0.exe
```

Use a local drive for the workspace. Windows does not provide typ0's command sandbox. Commands run with your account's permissions. To upgrade, replace the executable.

## Use

```sh
cd your-project
typ0       # start
typ0 -c    # or pick up where you left off
```

The first start shows whose models you can use: the [Vercel AI Gateway](https://vercel.com/ai-gateway), OpenAI, Anthropic, Google, xAI, DeepSeek, Mistral, OpenRouter, Groq, Ollama or LM Studio on your own machine, or any other server that speaks OpenAI's API. `/connect` brings that list back, and one line does the same: `typ0 login openai KEY`, or `typ0 login --url https://llm.example.com/v1 --name work KEY`. With a ChatGPT subscription you need no key: `typ0 login chatgpt` signs you in with your browser, and requests count against your plan.

Then say what you want done. `@` adds a file, `!` runs a command, `/` lists the rest, and `ctrl+d` leaves.

From the shell:

```sh
git diff | typ0 ask "what could break here?"

# writes the message for what is staged; writes the pull request of the branch
typ0 commit
typ0 pr

# one agent per line
ls src/*.py | typ0 each "add type hints to {}"

# several tries, the first that passes wins
typ0 race -n 3 --check "npm test" "fix the login bug"

# says what is wrong, and how to fix it
typ0 doctor
```

### Use a ChatGPT or Claude subscription

**Codex** uses browser OAuth with PKCE and sends requests directly to the Codex Responses API. On Linux the login step needs libcrypto.so.3. Open the link printed by the first command on the machine running typ0. The callback listens on localhost port 1455 or 1457 for three minutes.

```sh
typ0 login codex
typ0 -m codex/default
```

typ0 saves the tokens in `~/.typ0/codex.json` with owner-only permissions and refreshes them before expiry. Remove this file to forget the local login. `codex/default` selects `gpt-6.2-sol`. If your plan offers a different model, use `codex/<model-id>`.

**Claude Agent** uses the Anthropic Agent SDK. Install the SDK once with Node.js 22 and npm. Its platform package includes the runtime used for Claude sign-in. A separate Claude Code installation is unnecessary.

```sh
npm install --prefix "$HOME/.typ0/sdk" --save-exact @anthropic-ai/claude-agent-sdk@0.3.358 @modelcontextprotocol/sdk@1.32.3
typ0 login claude-agent
typ0 -m claude-agent/sonnet
```

The SDK manages the Claude login. typ0 looks for Node in `~/.typ0/sdk/node_modules/.bin` and then on PATH. The SDK runs one query per turn with its own tools disabled. It calls typ0 tools through MCP and waits for their results, including any required approvals.

Open `/model` or `/models`, type `codex` or `claude-agent` to filter, and press Enter to switch without losing the conversation. typ0 saves the selection. The picker and `typ0 models` include `codex/default` and the Claude Agent aliases `default`, `sonnet`, `opus` and `haiku` even before login. With a valid saved Codex token, typ0 also requests the models available to that account. An exact search for `codex` or `claude-agent` shows only that provider. Search for `openai/` to see gateway OpenAI models. The picker shows the newest visible Codex version per family. The Claude Agent SDK supplies version labels for its current aliases and any additional model families. Older releases stay out of the list, but you can select a supported version directly with `/model provider/model-id`. The picker uses the saved token without refreshing it. A Codex chat request refreshes an expired token.

Both routes stream text, accept text input and use a conservative 100,000-token context estimate. You can still enter an ID directly, for example `/model claude-agent/sonnet`. An explicit provider entry in config.json takes precedence over either shortcut.

## What it does

- **Works on code**: searches, reads and edits files, looks at pictures and PDFs, and shows each diff.
- **Takes it back**: `/undo` restores what a turn changed, in a git repository also what its commands changed.
- **Fences commands in**: on macOS and Linux 6.2 or later, a command can write only to your project, temporary folders and build caches, and cannot read places like `~/.ssh`, unless you say yes. It can still use the network. `/sandbox` changes this.
- **Asks when it matters**: `auto` asks before risky steps, `--mode ask` before every edit and most commands, `--mode full` never.
- **Fits your setup**: `AGENTS.md`, [skills](https://agentskills.io), MCP servers, and editors that speak the [Agent Client Protocol](https://agentclientprotocol.com).

typ0 is young. Use it in a project under version control, and look over what it changes.

## How fast, how small

<p align="center">
  <a href=".github/assets/typ0.mp4"><img src=".github/assets/typ0.gif" alt="typ0 0.0.2 next to fx in the benchmarks, then rewriting a small app" width="100%"></a>
</p>

The video shows typ0 0.0.2. These are the medians of 0.2.0 against [fx](https://github.com/vercel-labs/fx) 0.0.21, on an Apple M3 Pro ([full results](https://typ0.sh/bench.txt)):

| | typ0 0.2.0 | fx |
| --- | ---: | ---: |
| File on disk | **299 KB** | 7.9 MB |
| First frame | **4.8 ms** | 7.8 ms |
| Each streamed word on screen | **0.9 ms** | 14.5 ms |
| Memory at rest | **2.0 MB** | 9.6 MB |
| Memory at the peak of a long session | **3.1 MB** | 15.1 MB |

The Mac was in everyday use during this run, which slows both. The long session talks to a local server without encryption; with it, typ0 needs about 1 MB more. On Linux typ0 needs more there, as it still uses the system's libcurl.

How: one loop that waits, handles and draws only what changed. A network client of our own on macOS, and on Linux a library that loads at your first key press. And a compression of its own, so that most code stays packed until it runs.

## Build it

You need [Blood](https://blood-lang.org) 0.0.20 and LLVM 23. `tools/ci/setup.sh` shows what Linux needs on top.

```sh
git clone https://github.com/galfrevn/typ0 && cd typ0
tools/build.sh      # writes build/typ0
```

### Build for Windows

The Windows workflow builds in two stages because Blood 0.0.20 ships its compiler for Linux and macOS. To reproduce it locally, use the same source revision for both stages.

1. On a Linux build host with Blood and LLVM 23, run `bash tools/windows-object.sh`. This compiles the agent and Blood's Windows runtime into an x64 COFF object.
2. Copy `build/blood.obj` into the Windows checkout under `build\`. Run `tools\build.cmd` with Visual Studio Build Tools (Desktop development with C++ and the Windows SDK). It links the Win32 code into `build\typ0.exe`. Rebuild the object whenever the Blood sources change.

Run `tools\build.cmd test` with Node.js 22 or later and Git for Windows installed to exercise the console and CLI against a local test server.

`src/` holds the agent, one file per topic. `csrc/` is the C side, `tools/` builds and packs the file. Found a bug? [Open an issue](https://github.com/galfrevn/typ0/issues).

## License

[Apache-2.0](LICENSE). [What comes from others](THIRD_PARTY.md).
