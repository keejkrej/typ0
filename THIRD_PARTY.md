# What typ0 takes from others

- **Blood** (https://github.com/anomalyco/blood): the released files hold compiled parts of its standard library, under the license below.
  The landing page uses components, type and sounds of Blood's own page; see `site/src/blood/LICENSE`.
- **fx** (https://github.com/vercel-labs/fx, Apache-2.0): the layout of the terminal, its wording and part of the default palette follow fx.
- The colors of these themes come from their projects; colors too pale to read on their own background are darker or lighter here:
  - Catppuccin (https://github.com/catppuccin/palette, MIT)
  - Dracula (https://github.com/dracula/dracula-theme, MIT)
  - Everforest (https://github.com/sainnhe/everforest, MIT)
  - GitHub (https://github.com/primer/primitives, MIT)
  - Gruvbox (https://github.com/morhetz/gruvbox, MIT/X11)
  - Kanagawa (https://github.com/rebelot/kanagawa.nvim, MIT)
  - Monokai, by Wimer Hazenberg, as in Visual Studio Code (https://github.com/microsoft/vscode, MIT)
  - Nord (https://github.com/nordtheme/nord, MIT)
  - One Dark (https://github.com/atom/atom, MIT)
  - Rosé Pine (https://github.com/rose-pine/palette, MIT)
  - Solarized (https://github.com/altercation/solarized, MIT)
  - Tokyo Night (https://github.com/folke/tokyonight.nvim, Apache-2.0)
- The fonts of the landing page are under the OFL; see `site/public/fonts/*-OFL.txt`.

libcurl is not part of the file. typ0 loads the one of the system.

## Blood

    MIT License

    Copyright (c) 2026 Anomaly

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all
    copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
    SOFTWARE.

## Subscription providers

The Codex OAuth flow and Claude SDK integration follow the designs in OpenCode's [OpenAI provider](https://github.com/anomalyco/opencode/blob/6ee8f4a1e41f782874559b5161c33fecbb037901/packages/core/src/plugin/provider/openai.ts) and [Claude Agent provider](https://github.com/anomalyco/opencode/tree/6ee8f4a1e41f782874559b5161c33fecbb037901/packages/core/src/plugin/provider/claude-agent). The optional Claude integration loads the separately installed [Anthropic Agent SDK](https://www.npmjs.com/package/@anthropic-ai/claude-agent-sdk) and [MCP SDK](https://www.npmjs.com/package/@modelcontextprotocol/sdk).
