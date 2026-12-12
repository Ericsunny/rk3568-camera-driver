import {createServer} from 'node:http'
import {spawn} from 'node:child_process'
import {readFileSync} from 'node:fs'
import {fileURLToPath} from 'node:url'
import {Samples} from './metrics.mjs'

const host = '127.0.0.1'
const port = 18368
const origin = 'http://' + host + ':' + port
const lifetime = 900000
const assets = new Map([['/', 'index.html'], ['/monitor.css','monitor.css'],
  ['/app.js','app.js'], ['/mark.svg','mark.svg']].map(([route, name]) =>
  [route, {body:readFileSync(new URL('public/'+name, import.meta.url)),
    type:({'html':'text/html',css:'text/css',js:'text/javascript',svg:'image/svg+xml'})[name.split('.').pop()]}]))

function openCollector() {
  return spawn('ssh', ['-T','-o','BatchMode=yes','-o','StrictHostKeyChecking=yes',
    '-o','ConnectTimeout=6','-o','ServerAliveInterval=5','-o','ServerAliveCountMax=2',
    '-o','ClearAllForwardings=yes','rkboard','exec /opt/entrance/monitor/s22/rkcammon-web --dashboard'],
    {windowsHide:true,stdio:['pipe','pipe','pipe']})
}
const message = (event, data) => 'event: '+event+'\ndata: '+JSON.stringify(data)+'\n\n'

// A single child is shared by all tabs. No file writes or board-side HTTP listener.
export class Relay {
  constructor(open=openCollector) {
    this.open=open
    this.clients=new Set()
    this.history=[]
    this.samples=new Samples()
    this.state='connecting'
    this.attempts=0
  }
  broadcast(event,data) {
    const text=message(event,data)
    for (const res of this.clients) {
      if (res.writableLength > 128*1024) res.destroy()
      else res.write(text)
    }
  }
  stateTo(state) {
    if (state!=='live') this.samples.reset()
    this.state=state
    this.broadcast('status',state)
  }
  subscribe(res) {
    clearTimeout(this.idle)
    this.clients.add(res)
    this.history=this.history.filter(r=>Date.now()-r.at<lifetime)
    res.write('retry: 2500\n\n'+message('history', this.history)+message('status', this.state))
    res.on('close',()=>{
      this.clients.delete(res)
      if (!this.clients.size) {
        this.control(false)
        this.idle=setTimeout(()=>this.stop(),2000)
      }
    })
    if (!this.child && !this.retry) this.start()
  }
  control(enabled) {
    if (!this.clients.size && enabled) return false
    if (!this.child?.stdin.writable || (enabled && this.state!=='live')) return false
    // The board accepts these two single-byte controls only.
    this.child.stdin.write(enabled ? '1' : '0')
    return true
  }
  stop() {
    clearTimeout(this.retry)
    this.retry=null
    clearTimeout(this.idle)
    clearTimeout(this.watch)
    const p=this.child
    this.child=null
    if (p) {
      p.stdin.end()
      const timer=setTimeout(()=>{ if (p.exitCode===null) p.kill() },2500)
      p.once('close',()=>clearTimeout(timer))
    }
    this.stateTo('connecting')
  }
  start() {
    this.retry=null
    if (!this.clients.size || this.child) return
    const child=this.child=this.open()
    let buffer=''
    const fail=()=>{
      if (this.child!==child) return
      clearTimeout(this.watch)
      this.child=null
      child.stdin.end()
      if (child.exitCode===null) child.kill()
      this.stateTo('offline')
      if (this.clients.size) this.retry=setTimeout(()=>this.start(),Math.min(15000,1500*2**Math.min(4,this.attempts++)))
    }
    this.watch=setTimeout(fail,10000)
    child.once('error',fail)
    child.once('close',fail)
    child.stdin.on('error',fail)
    child.stderr.resume()
    child.stdout.setEncoding('utf8')
    child.stdout.on('data',chunk=>{
      if (child!==this.child) return
      buffer+=chunk
      if (buffer.length>65536) return fail()
      const lines=buffer.split('\n')
      buffer=lines.pop()
      for (const line of lines) {
        if (!line.trim()) continue
        let next
        try { next=this.samples.decode(line) }
        catch { return fail() }
        clearTimeout(this.watch)
        this.watch=setTimeout(fail,4500)
        this.attempts=0
        if (this.state!==next.state) this.stateTo(next.state)
        if (!next.sample) continue
        const r=next.sample
        const prev=this.history.at(-1)
        if (prev && (r.key!==prev.key || r.at<=prev.at)) this.history=[]
        this.history.push(r)
        while (this.history.length>901 || r.at-this.history[0].at>lifetime) this.history.shift()
        this.broadcast('sample',r)
      }
    })
  }
}

export function makeServer(relay=new Relay()) {
  const server=createServer((req,res)=>{
    const end=(code,txt='')=>{res.writeHead(code);res.end(txt)}
    res.setHeader('Cache-Control','no-store')
    res.setHeader('Content-Security-Policy',"default-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'")
    res.setHeader('X-Content-Type-Options','nosniff')
    res.setHeader('Cross-Origin-Resource-Policy','same-origin')
    const headers=req.headers
    const navigation=req.method==='GET' && req.url==='/' && headers['sec-fetch-mode']==='navigate'
    if (headers.host!==host+':'+port || (headers.origin && headers.origin!==origin) ||
        (!navigation && ['cross-site','same-site'].includes(headers['sec-fetch-site']))) return end(403)
    if (req.method==='POST') {
      if (headers.origin!==origin || headers['x-rk-monitor']!=='local') return end(403)
      if (!['/probe/start','/probe/stop'].includes(req.url)) return end(404)
      return end(relay.control(req.url==='/probe/start') ? 204 : 409)
    }
    if (req.method!=='GET') return end(405)
    const asset=assets.get(req.url)
    if (asset) {
      res.writeHead(200,{'Content-Type':asset.type+'; charset=utf-8'})
      return res.end(asset.body)
    }
    if (req.url!=='/events') return end(404)
    if (relay.clients.size>=8) return end(503)
    res.writeHead(200,{'Content-Type':'text/event-stream; charset=utf-8','Connection':'keep-alive'})
    relay.subscribe(res)
  })
  server.shutdown=()=>{
    for (const client of relay.clients) client.end()
    relay.clients.clear()
    relay.stop()
    server.close()
  }
  return server
}

if (process.argv[1]===fileURLToPath(import.meta.url)) {
  const server=makeServer()
  server.listen(port,host,()=>console.log('rkcammon  '+origin))
  process.once('SIGINT',server.shutdown)
  process.once('SIGTERM',server.shutdown)
}
