import {test} from 'node:test'
import assert from 'node:assert/strict'
import {EventEmitter} from 'node:events'
import {PassThrough} from 'node:stream'
import {request} from 'node:http'
import {once} from 'node:events'
import {Samples} from './metrics.mjs'
import {Relay,makeServer} from './server.mjs'

function record(i, props={}, instance='10000000000000001') {
  const t=5e9+i*1e9
  const frame={serial:i+1,sent_ns:t,complete_ns:t-1,phase:2,epoch:1,generation:1,
    completed:30*i,received:15*i,accepted:15*i,health:1,reject:[0,0,0,0,0,0],stale:0,
    volume_state:1,volume_sample_ms:5000,free_mb:2000,valid_ns:t-1,
    result_age:{accept_ns:t-1,src_to_accept_ns:53000000,src_to_ready_ns:51000000,
      ready_to_accept_ns:2000000},...props}
  return JSON.stringify({owner:1,recorder:2,instance:'ID',schema_version:2,now_ns:t+400000000,
    frame,host:{probe:{left:0},cores:[0,1,2,3]}}).replace('"ID"',instance)
}

test('admission masks, delayed apply, recovery and counters',()=>{
  const c=new Samples()
  for(const [i,[wanted,applied]] of [[0,0],[1,0],[1,1],[2,2],[3,3],[0,3],[0,0]].entries()){
    const s=JSON.parse(record(i,{admission:applied,preroll_ready:1,throttled:0,cooldown:0,open_reject:[1,2,3,4,5,6]}))
    Object.assign(s,{schema_version:3,admission:wanted,blocked_ms:2000})
    const g=c.decode(JSON.stringify(s)).sample.gate
    assert.equal(g.allowed,!(wanted|applied))
    assert.equal(g.mismatch,wanted!==applied)
    assert.deepEqual(g.counters,[1,2,3,4,5,6])
    assert.equal(g.seconds,2)
  }
})

test('monotonic delta rates, exact instance keys and separate age clocks',()=>{
  const samples=new Samples()
  const first=samples.decode(record(1),0).sample
  assert.equal(first.fps,null)
  assert.equal(first.hz,null)
  assert.match(first.key,/^10000000000000001\//)
  const b=samples.decode(record(2),321).sample
  assert.deepEqual([b.fps,b.hz,b.age,b.ready,b.lag],[30,15,53,51,2])
  assert.equal(samples.decode(record(3,{},'10000000000000002')).sample.fps,null)
  assert.equal(samples.decode(record(4,{generation:2})).sample.hz,null)
  assert.equal(samples.decode(record(5,{generation:2,accepted:0})).sample.hz,null)
  assert.equal(samples.decode(record(21)).sample.free,null)
})
test('invalid progress, offline detector and stale values do not become zero',()=>{
  const a=new Samples()
  assert.equal(a.decode('{"unavailable":true}').state,'waiting')
  assert.equal(a.decode(record(3,{complete_ns:1})).state,'stalled')
  assert.equal(a.decode(record(4,{health:4})).sample.age,null)
  assert.equal(a.decode(record(5,{result_age:null})).sample.age,null)
  assert.equal(a.decode(record(6,{phase:3})).state,'stalled')
  assert.throws(()=>a.decode(record(6,{stale:2})))
  assert.throws(()=>a.decode(record(7).replace('53000000','73000000')))
  assert.throws(()=>a.decode('{}'))
})
function fakeChild(){
  const p=new EventEmitter()
  for(const key of ['stdin','stdout','stderr']) p[key]=new PassThrough()
  p.kill=()=>{p.exitCode=0}
  p.exitCode=null
  p.stdin.on('finish',()=>{p.exitCode=0;p.emit('close')})
  return p
}
function client(){
  return Object.assign(new EventEmitter(),{write(s){this.messages.push(s)},messages:[],writableLength:0})
}
test('one SSH stream, partial lines, shared controls, reconnect and session isolation',async()=>{
  const children=[]
  const relay=new Relay(()=>{const c=fakeChild();children.push(c);return c})
  const a=client(), b=client()
  try {
    relay.subscribe(a)
    relay.subscribe(b)
    assert.equal(children.length,1)
    const p=children[0],line=record(1)
    p.stdout.write(line.slice(0,50))
    assert.equal(relay.history.length,0)
    p.stdout.write(line.slice(50)+'\n')
    assert.equal(relay.history.length,1)
    assert.equal(relay.control(true),true)
    assert.equal(p.stdin.read().toString(),'1')
    a.emit('close')
    assert.equal(relay.clients.size,1)
    p.emit('close')
    assert.equal(relay.state,'offline')
    assert.match(b.messages.at(-1),/offline/)
    await new Promise(resolve=>setTimeout(resolve,1700))
    assert.equal(children.length,2)
    children[1].stdout.write(record(2,{generation:3})+'\n')
    assert.equal(relay.state,'live')
    assert.equal(relay.history.length,1)
    b.emit('close')
    assert.equal(children[1].stdin.read().toString(),'0')
  } finally { relay.stop() }
})
test('loopback relay rejects unexpected host, cross-origin, and unauthorised probe requests',async()=>{
  const srv=makeServer()
  srv.listen(0,'127.0.0.1')
  await once(srv,'listening')
  const query=(path,headers={},method='GET')=>new Promise((resolve,reject)=>{
    request({hostname:'127.0.0.1',port:srv.address().port,path,method,
      headers:{Host:'127.0.0.1:18368',...headers}},r=>{r.resume();resolve(r.statusCode)}).on('error',reject).end()
  })
  try{
    assert.equal(await query('/'),200)
    const nav={'Sec-Fetch-Site':'cross-site','Sec-Fetch-Mode':'navigate'}
    assert.equal(await query('/',nav),200)
    assert.equal(await query('/events',nav),403)
    assert.equal(await query('/',{Host:'unexpected.invalid'}),403)
    assert.equal(await query('/events',{Origin:'https://example.org'}),403)
    assert.equal(await query('/probe/start',{},'POST'),403)
    assert.equal(await query('/probe/start',{Origin:'http://127.0.0.1:18368','X-RK-Monitor':'local'},'POST'),409)
    assert.equal(await query('/../server.mjs'),404)
  } finally {srv.shutdown()}
})
