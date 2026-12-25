import assert from 'node:assert/strict'
import {spawn} from 'node:child_process'
import {once} from 'node:events'
import {createServer} from 'node:http'
import {copyFileSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync} from 'node:fs'
import {tmpdir} from 'node:os'
import {join, resolve} from 'node:path'

const exe = resolve('build/typ0.exe')
const home = mkdtempSync(join(tmpdir(), 'typ0 test '))
const requests = []
const server = createServer(async (req, res) => {
  if (req.method === 'GET') return res.end('{"data":[{"id":"smoke/model","type":"language"}]}')
  let body = ''
  req.setEncoding('utf8')
  for await (const chunk of req) body += chunk
  const {messages} = JSON.parse(body)
  requests.push(messages)
  const tools = [
    ['write', {path:'hello.txt', content:'hello\n'}],
    ['bash', {command:'echo from-the-shell'}]
  ]
  const call = tools[requests.length-1]
  const delta = call ? {tool_calls:[{index:0, id:'call_'+requests.length, type:'function',
    function:{name:call[0], arguments:JSON.stringify(call[1])}}]} : {content:'done ✓'}
  res.writeHead(200, {'Content-Type':'text/event-stream'})
  res.write('data: '+JSON.stringify({choices:[{index:0,delta}]})+'\n\n')
  res.end('data: '+JSON.stringify({choices:[{index:0,delta:{},finish_reason:call?'tool_calls':'stop'}]})+'\n\ndata: [DONE]\n\n')
})
server.listen(0,'127.0.0.1')
await once(server,'listening')
async function run(args, expected=0, input='', program=exe) {
  const child = spawn(program,args,{cwd:program===exe?home:process.cwd(),timeout:20000,env:{
    SystemRoot:process.env.SystemRoot, Path:process.env.Path, TEMP:home, TMP:home,
    TYP0_RELEASES:'http://127.0.0.1:'+server.address().port, HOME:home, USERPROFILE:home, AI_GATEWAY_API_KEY:'test',
    TYP0_BASE_URL:'http://127.0.0.1:'+server.address().port+'/v1', TYP0_MODEL:'smoke/model'
  }})
  let out='', err=''
  child.stdout.setEncoding('utf8').on('data',s=>out+=s)
  child.stderr.setEncoding('utf8').on('data',s=>err+=s)
  child.stdin.end(input)
  const [code] = await once(child,'close')
  assert.equal(code,expected,JSON.stringify({args,out,err,code}))
  return expected ? err : out
}
try {
  await run([],0,'',resolve('build/console.exe'))
  assert.match(await run(['--version']),/^typ0 \d/)
  assert.match(await run(['--help']),/usage: typ0/)
  await run(['--invalid'],2)
  const login = ['login','claude-agent']
  const hint = await run(login,1)
  assert.ok(hint.includes('npm install --prefix "$HOME/.typ0/sdk" --save-exact @anthropic-ai/claude-agent-sdk@'))
  assert.match(hint,/@modelcontextprotocol\/sdk@.*\r?\ntyp0 login claude-agent/)
  assert.doesNotMatch(hint,/No such file or directory/)
  const modules = join(home,'.typ0','sdk','node_modules')
  const sdk = join(modules,'@anthropic-ai','claude-agent-sdk')
  const mcp = join(modules,'@modelcontextprotocol','sdk')
  const runtime = sdk+'-win32-x64'
  for (const dir of [sdk,mcp,runtime]) mkdirSync(dir,{recursive:true})
  writeFileSync(join(sdk,'sdk.mjs'),'')
  writeFileSync(join(mcp,'package.json'),'{}')
  copyFileSync('build/console.exe',join(runtime,'claude.exe'))
  assert.match(await run(login),/Claude login started/)
  rmSync(join(home,'.typ0','sdk'),{recursive:true})
  const init = {jsonrpc:'2.0', id:1, method:'initialize', params:{protocolVersion:1}}
  assert.equal(JSON.parse(await run(['acp'],0,JSON.stringify(init)+'\n')).result.agentInfo.name,'typ0')
  const result = await run(['ask','--full-access','--json','test "quotes" ☃','-'],0,'piped text\n')
  assert.match(result,/done ✓/)
  assert.match(JSON.stringify(requests[0]),/piped text/)
  assert.equal(readFileSync(join(home,'hello.txt'),'utf8'),'hello\n')
  assert.ok(requests[2].some(m=>m.role==='tool' && JSON.stringify(m).includes('from-the-shell')))
  assert.ok((await run(['sessions'])).trim())
  assert.ok(requests[0].some(m=>m.role==='user' && JSON.stringify(m).includes('☃')))
  const report = await run(['doctor','--json'])
  assert.match(report,/"state":"ok","name":"git"/)
} finally {
  server.close()
  rmSync(home,{recursive:true,force:true})
}
