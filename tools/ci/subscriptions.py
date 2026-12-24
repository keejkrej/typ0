"""Offline subscription smoke tests. Redirect only a disposable build to localhost."""
import base64
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit
from urllib.request import urlopen
from urllib.error import HTTPError


def b64(data):
    return base64.urlsafe_b64encode(data).decode().rstrip("=")


class Provider(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/gateway/models":
            self.server.gateway_requests += 1
            assert self.headers.get("Authorization") == "Bearer gateway-key"
            data = dict(data=[dict(id="openai/gateway-test", type="language", tags=["tool-use"])])
        elif self.path.startswith("/models?client_version="):
            assert self.path == "/models?client_version=0.180.0"
            assert self.headers["Authorization"] == "Bearer fresh"
            assert self.headers["ChatGPT-Account-Id"] == "acct"
            data = dict(models=[
                dict(slug="test", visibility="list", supported_in_api=True),
                dict(slug="gpt-6.2-sol", visibility="list", supported_in_api=True),
                dict(slug="gpt-6.10-sol", visibility="list", supported_in_api=True),
                dict(slug="gpt-6-sol", visibility="list", supported_in_api=True),
                dict(slug="gpt-6.1-terra", visibility="list", supported_in_api=True),
                dict(slug="hidden", visibility="hide", supported_in_api=True),
                dict(slug="unavailable", visibility="list", supported_in_api=False),
                dict(slug="test", visibility="list", supported_in_api=True),
            ])
        else:
            assert self.headers.get("Authorization") is None
            data = dict(data=[])
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps(data).encode())

    def do_POST(self):
        data = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/token":
            form = parse_qs(data.decode())
            if form["grant_type"] == ["authorization_code"]:
                assert form["code"] == ["test+code"]
                assert b64(hashlib.sha256(form["code_verifier"][0].encode()).digest()) == self.server.challenge
                payload = b64(b'{"https://api.openai.com/auth":{"chatgpt_account_id":"acct"}}')
                response = dict(access_token="old", id_token=f"x.{payload}.y",
                                expires_in=1, refresh_token="abc+/=")
            else:
                assert form["refresh_token"] == ["abc+/="]
                response = dict(access_token="fresh", refresh_token="rotated", expires_in=3600)
            self.send_response(200)
            self.end_headers()
            self.wfile.write(json.dumps(response).encode())
            return
        assert self.path == "/responses"
        assert self.headers["Authorization"] == "Bearer fresh"
        assert self.headers["ChatGPT-Account-Id"] == "acct"
        body = json.loads(data)
        assert not body["store"] and body["stream"] and body["model"] == "test"
        assert any(t["name"] == "write" for t in body["tools"])
        last = body["input"][-1]
        if last.get("type") == "function_call_output":
            assert last["call_id"] == body["input"][-2]["call_id"] == "call_test"
            events = [dict(type="response.output_text.delta", delta=s) for s in ("fin", "ished.")]
        else:
            assert last["role"] == "user"
            args = json.dumps(dict(path="hello.txt", content="hello"))
            item = dict(type="function_call", call_id="call_test", name="write", arguments=args)
            events = [dict(type="response.output_item.done", output_index=1, item=item)]
        events.append(dict(type="response.completed", response={}))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        for event in events:
            self.wfile.write(("data: " + json.dumps(event) + "\n\n").encode())


def login(exe, env, server):
    with subprocess.Popen([exe, "login", "codex"], stderr=subprocess.PIPE, text=True, env=env) as p:
        try:
            assert "browser" in p.stderr.readline()
            fields = parse_qs(urlsplit(p.stderr.readline().strip()).query)
            server.challenge = fields["code_challenge"][0]
            url = fields["redirect_uri"][0] + "?code=test%2Bcode&state="
            try:
                urlopen(url + "bad", timeout=3)
                raise AssertionError("invalid state accepted")
            except HTTPError as e:
                assert e.code == 400
            assert urlopen(url + fields["state"][0], timeout=3).status == 200
            assert p.wait(timeout=10) == 0, p.stderr.read()
        finally:
            if p.poll() is None:
                p.kill()


def mock_sdk(home):
    modules = home / ".typ0/sdk/node_modules"
    sdk = modules / "@anthropic-ai/claude-agent-sdk"
    sdk.mkdir(parents=True)
    mcp = modules / "@modelcontextprotocol/sdk"
    (mcp / "server").mkdir(parents=True)
    (mcp / "server/index.js").write_text("""
exports.Server = class {setRequestHandler(name, fn) { this[name] = fn }}
""")
    (mcp / "types.js").write_text('exports.ListToolsRequestSchema="list"; exports.CallToolRequestSchema="call"')
    (sdk / "sdk.mjs").write_text("""
import assert from "node:assert/strict"
export function query({prompt, options}) {
    if (typeof prompt === "string") return chat(options)
    return {
        close() {},
        async supportedModels() {
            return [
                {value:"default", resolvedModel:"claude-opus-5-6", displayName:"Default"},
                {value:"claude-opus-5-5", displayName:"Opus 5.5"},
                {value:"opus", resolvedModel:"claude-opus-5-6", displayName:"Opus 5.6"},
                {value:"sonnet", resolvedModel:"claude-sonnet-5-6", displayName:"Sonnet 5.6"},
                {value:"haiku", resolvedModel:"claude-haiku-5-5", displayName:"Haiku 5.5"},
                {value:"claude-haiku-4-5-20251001", displayName:"Haiku 4.5"},
                {value:"fable", resolvedModel:"claude-fable-5-2", displayName:"Fable 5.2"},
            ]
        }
    }
}
async function* chat(options) {
    assert.equal(process.env.ANTHROPIC_API_KEY, undefined)
    assert.equal(options.model, "test")
    assert.equal(options.permissionMode, "dontAsk")
    assert.deepEqual(options.tools, [])
    const server = options.mcpServers.typ0.instance
    assert((await server.list()).tools.some(t => t.name === "write"))
    const result = await server.call({params:{name:"write", arguments:{path:"hello.txt",content:"hello"}}})
    assert(result.content[0].text)
    yield {type:"stream_event",event:{type:"content_block_delta",delta:{type:"text_delta",text:"finished."}}}
    yield {type:"result", subtype:"success", result:"finished."}
}
""")


def main():
    with tempfile.TemporaryDirectory() as work, ThreadingHTTPServer(("127.0.0.1", 0), Provider) as server:
        root = Path(work)
        for folder in ("src", "csrc"):
            shutil.copytree(folder, root / folder)
        shutil.copy("package.blood", root)
        base = f"http://127.0.0.1:{server.server_port}"
        for file, url, target in [
            ("oauth", "https://auth.openai.com/oauth/token", base + "/token"),
            ("providers", "https://chatgpt.com/backend-api/codex", base),
            ("config", "https://ai-gateway.vercel.sh/v1", base + "/gateway"),
        ]:
            path = root / "src" / (file + ".blood")
            assert url in path.read_text()
            path.write_text(path.read_text().replace(url, target))
        exe = root / "typ0"
        subprocess.run(["blood", "build", "-o", str(exe)], cwd=root, check=True)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        env = dict(HOME=work, PATH=os.environ["PATH"], ANTHROPIC_API_KEY="unused")
        login(exe, env, server)
        tokens = root / ".typ0/codex.json"
        assert tokens.stat().st_mode & 0o077 == 0
        mock_sdk(root)
        for provider in ("codex", "claude-agent"):
            for mode in ("full", "ask"):
                result = subprocess.run([exe, "ask", "--mode", mode, "-m", provider + "/test", "say hello"],
                                        env=env, cwd=root, capture_output=True, input="", text=True, timeout=15)
                assert result.returncode == 0 and result.stdout.count("finished.") == 1, result
                output = root / "hello.txt"
                if mode == "full":
                    assert output.read_text() == "hello"
                    output.unlink()
                else:
                    assert not output.exists()
            print(provider, "passed")
        assert json.loads(tokens.read_text())["refresh_token"] == "rotated"
        server.gateway_requests = 0
        def models():
            return subprocess.check_output([exe, "models"], env=env, cwd=root, text=True, timeout=20).splitlines()
        listed = models()
        assert server.gateway_requests == 0
        assert all(m.startswith(("codex/", "claude-agent/")) for m in listed)
        env["AI_GATEWAY_API_KEY"] = "gateway-key"
        assert "openai/gateway-test" in models()
        assert server.gateway_requests == 1
        del env["AI_GATEWAY_API_KEY"]
        env["TYP0_BASE_URL"] = base
        for model in ["codex/default", "codex/test", "claude-agent/default", "claude-agent/sonnet",
                      "claude-agent/opus", "claude-agent/haiku", "claude-agent/fable",
                      "codex/gpt-6.10-sol", "codex/gpt-6.1-terra"]:
            assert listed.count(model) == 1, listed
        assert not set(listed).intersection({"codex/gpt-6.2-sol", "codex/gpt-6-sol",
                                             "claude-agent/claude-opus-5-5", "claude-agent/claude-haiku-4-5-20251001"})
        assert "codex/hidden" not in listed and "codex/unavailable" not in listed
        (root / ".typ0/config.json").write_text(json.dumps({"providers":{"codex":{"base_url":base}}}))
        assert not any(m.startswith("codex/") for m in models())
        print("subscription catalog passed")
        server.shutdown()


if __name__ == "__main__":
    main()
