'use strict'
const $ = id => document.getElementById(id)
const text = (id, value) => {
  const el=$(id), s=String(value)
  if (el.textContent!==s) el.textContent=s
}
const finite = Number.isFinite
const fmt = (v, n=0, unit='') => finite(v) ? v.toFixed(n)+unit : '—'
const clock = ms => new Date(ms).toLocaleTimeString('zh-CN',{hour12:false})
const count = n => finite(n) ? n.toLocaleString('en-US') : '—'
const mib = kib => fmt(finite(kib) ? kib/1024 : null,1,' MiB')
const paths={
  pause:'M8 5v14M16 5v14',
  play:'M6 4L19 12 6 20Z',
  download:'M12 3v12m-5-5 5 5 5-5M4 15v5h16v-5',
  pulse:'M2 12h5l3-8 4 16 3-8h5',
  thermo:'M9 14V5a3 3 0 0 1 6 0v9a4.5 4.5 0 1 1-6 0ZM12 10v8',
  video:'M3 6h12v12H3ZM15 10l6-3v10l-6-3',
  target:'M8 3H4a1 1 0 0 0-1 1v4m13-5h4a1 1 0 0 1 1 1v4M3 16v4a1 1 0 0 0 1 1h4m13-5v4a1 1 0 0 1-1 1h-4M8 12a4 4 0 1 0 8 0 4 4 0 1 0-8 0',
  time:'M4 13a8 8 0 1 0 16 0 8 8 0 1 0-16 0M12 13l3-3M10 2h4m-2 0v3m6 2 2-2',
  chip:'M5 5h14v14H5ZM9 9h6v6H9ZM9 2v3m6-3v3M9 19v3m6-3v3M2 9h3m-3 6h3m14-6h3m-3 6h3'
}
function icon(name) {
  return '<svg aria-hidden="true" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"><path d="'+paths[name]+'"/></svg>'
}
for(const el of document.querySelectorAll('[data-icon]')) el.outerHTML=icon(el.dataset.icon)
const tones=['#2067e9','#039b89','#df8019','#7951d6']
const metrics=[
  ['fps','主路处理帧率','fps','video',1],['hz','检测接受频率','Hz','target',1],
  ['age','结果年龄','ms','time',2],['npu','NPU 负载','%','chip',0]
]
const charts={
  fps:[['fps','主路处理',0],['hz','检测接受',1]],
  hz:[['hz','接受结果',1],['sideFps','副路采集',0]],
  age:[['age','源帧到接受',2],['ready','源帧到就绪',0],['lag','传递与等待',1]],
  npu:[['npu','NPU',3],['cpu','CPU',0]]
}
const phases=[
  ['detect_ms','预处理到结果'],['infer_ms','推理与后处理'],['run_ms','RKNN run'],['get_ms','获取输出'],
  ['post_ms','后处理墙钟'],['post_cpu_ms','后处理 CPU'],['wait_ms','NPU 等待'],['rga','RGA 忙碌估计']
]
const fields={
  storageList:{admit:'新开段准入',blocks:'要求 / 已应用 · 禁止时长',reasons:'原因与拒绝次数',orphans:'未决段 / 字节',volume:'eMMC 状态',free:'可用空间',recording:'事件录像',queue:'待写入数据',deliveries:'已交付 / 待交付',clients:'RTSP 客户端',lagPackets:'预览滞后包数'},
  videoList:{mainFps:'主路采集',sideFps:'副路采集',loss:'ISP 丢帧（主 / 副）',gaps:'主路序号缺口次数',encoder:'编码失败',returns:'回队失败'},
  detectList:{received:'收到结果',accepted:'已接受',positive:'命中结果',stale:'年龄检查拒绝',mismatch:'其他匹配拒绝',gen:'检测代次'},
  deliveryList:{sealed:'已封段',failed:'封段失败',errors:'交付错误',retries:'交付重试',refused:'拒绝开段',skipped:'预览跳过'}
}
for (const [id,labels] of Object.entries(fields))
  $(id).innerHTML=Object.entries(labels).map(([k,v])=>'<dt>'+v+'</dt><dd id="'+k+'">—</dd>').join('')
$('kpis').innerHTML=metrics.map(([key,name,unit,symbol],i)=>
  '<button type="button" class="kpi" data-key="'+key+'" aria-pressed="'+(i===0)+'">'+
  '<span class="klabel"><i>'+icon(symbol)+'</i>'+name+'</span>'+
  '<span class="num"><b id="k-'+key+'">—</b><span>'+unit+'</span></span>'+
  '<canvas aria-hidden="true" id="spark-'+key+'"></canvas><span id="f-'+key+'" class="kfoot">等待采样</span></button>').join('')
$('phases').innerHTML=phases.map(([k,title])=>'<div>'+title+'<b id="p-'+k+'">—</b></div>').join('')
$('cores').innerHTML=[0,1,2,3].map(i=>'<div>核 '+i+'<b id="core'+i+'">—</b></div>').join('')
const buttons=[...document.querySelectorAll('[data-key]')]
buttons.forEach((button,i)=>{
  button.style.setProperty('--tone',tones[i])
  button.onclick=()=>select(button.dataset.key)
})
let historyRows=[],frozen=null,selected='fps',span=60,state='connecting',lastData=0,hover=null,requesting=false
const view=()=>frozen || historyRows
function select(key){
  selected=key
  buttons.forEach(b=>b.setAttribute('aria-pressed',String(b.dataset.key===key)))
  text('plotTitle',({fps:'处理与检测',hz:'副路与检测',age:'检测结果年龄',npu:'硬件负载'})[key]+'趋势')
  $('keys').replaceChildren()
  for(const [,label,tone] of charts[key]){
    const legend=document.createElement('span')
    legend.className='legend'
    legend.innerHTML='<i></i>'+label
    legend.firstChild.style.background=tones[tone]
    $('keys').append(legend)
  }
  hover=null
  draw()
}
for(const b of document.querySelectorAll('[data-span]')) b.onclick=()=>{
  span=Number(b.dataset.span)
  for(const item of $('ranges').children) item.setAttribute('aria-pressed',String(item===b))
  hover=null
  draw()
}
function surface(id) {
  const canvas=$(id), ratio=window.devicePixelRatio||1
  const w=canvas.clientWidth, h=canvas.clientHeight
  if (!w || !h) return null
  if (canvas.width!==Math.round(w*ratio) || canvas.height!==Math.round(h*ratio)){
    canvas.width=Math.round(w*ratio)
    canvas.height=Math.round(h*ratio)
  }
  const c=canvas.getContext('2d')
  c.setTransform(ratio,0,0,ratio,0,0)
  c.clearRect(0,0,w,h)
  return {c,w,h}
}
function path(c,rows,key,color,x,y,bottom,fill) {
  let segment=[],last=0
  function stroke(){
    if (!segment.length) return
    const [startX,startY]=segment[0]
    c.beginPath()
    c.moveTo(startX,startY)
    for (const [px,py] of segment.slice(1)) c.lineTo(px,py)
    c.lineWidth=1.9
    c.lineJoin='round'
    c.strokeStyle=color
    c.stroke()
    const [endX,endY]=segment.at(-1)
    if (fill){
      c.lineTo(endX,bottom)
      c.lineTo(startX,bottom)
      const gradient=c.createLinearGradient(0,0,0,bottom)
      gradient.addColorStop(0,color+'2b')
      gradient.addColorStop(1,color+'02')
      c.fillStyle=gradient
      c.fill()
    }
    c.beginPath()
    c.arc(endX,endY,fill===2?2:3,0,2*Math.PI)
    c.fillStyle=color
    c.fill()
    segment=[]
  }
  for(const row of rows){
    if (!finite(row[key]) || row.at-last>3000) stroke()
    if (finite(row[key])) segment.push([x(row.at),y(row[key])])
    last=row.at
  }
  stroke()
}
function draw(){
  const rows=view(), last=rows.at(-1)?.at || 0
  const recent=rows.filter(r=>last-r.at<=span*1000)
  const series=charts[selected]
  const chart=surface('graph')
  if (!chart) return
  const {w,h,c}=chart
  const left=35, right=w-24, bottom=h-28, top=17
  const start=last-Math.max(10000,Math.min(span*1000,last-(recent[0]?.at||0)))
  const x=at=>left+(at-start)*(right-left)/(last-start)
  const values=recent.map(r=>r[selected]).filter(finite)
  const peak=Math.max(0,...series.flatMap(([key])=>recent.map(r=>r[key]).filter(finite)))
  const ceiling=selected==='npu'?100:Math.max(selected==='age'?80:40,20*Math.ceil(peak/20))
  const y=v=>bottom-(bottom-top)*v/ceiling
  c.font='12px Segoe UI, system-ui'
  c.fillStyle='#677892'
  c.textBaseline='middle'
  c.textAlign='right'
  for(let i=0;i<=4;i++){
    const value=i*ceiling/4, py=y(value)
    c.fillText(String(value),left-9,py)
    c.beginPath()
    c.moveTo(left,py)
    c.lineTo(right,py)
    c.strokeStyle='#e6ecf3'
    c.lineWidth=1
    c.stroke()
  }
  const nt=w<440?2:w<610?4:6
  c.textAlign='center'
  if(last) for(let i=0;i<=nt;i++){
    const t=start+(last-start)*i/nt
    c.fillText(clock(t),x(t),h-10)
  }
  for(const [key,,tone] of series) path(c,recent,key,tones[tone],x,y,bottom,key===selected?1:0)
  $('nothing').hidden=!!values.length
  const unit=metrics.find(m=>m[0]===selected)[2]
  const unitText=unit==='fps'?'fps / Hz':unit==='Hz'?'Hz / fps':unit
  text('duration',recent.length?recent.length+' 个采样点 · '+unitText:'等待采样')
  const sorted=[...values].sort((a,b)=>a-b)
  const p95=sorted[Math.ceil(sorted.length*.95)-1]
  text('summary',values.length?'均值 '+fmt(values.reduce((a,b)=>a+b)/values.length,2)+'   ·   采样 P95 '+fmt(p95,2)+' '+unit:'')
  $('tip').hidden=true
  if (hover!==null && recent.length){
    const chosen=recent.reduce((a,b)=>Math.abs(x(b.at)-hover)<Math.abs(x(a.at)-hover)?b:a)
    const px=x(chosen.at)
    c.beginPath()
    c.moveTo(px,top)
    c.lineTo(px,bottom)
    c.strokeStyle='#899ab0'
    c.stroke()
    let description=clock(chosen.at)
    for(const [key,label,tone] of series){
      const val=chosen[key]
      description+='\n'+label+'   '+fmt(val,2,key==='hz'?' Hz':key==='fps'||key==='sideFps'?' fps':' '+unit)
      if (!finite(val)) continue
      c.beginPath()
      c.arc(px,y(val),4,0,2*Math.PI)
      c.fillStyle=tones[tone]
      c.fill()
    }
    text('tip',description)
    const tip=$('tip')
    tip.hidden=false
    tip.style.left=Math.max(0,px+tip.offsetWidth+16>w?px-tip.offsetWidth-10:px+10)+'px'
    tip.style.top='7px'
  }
}
function drawSparks(){
  const rows=view().slice(-36)
  if(!rows.length) {
    for(const [key] of metrics) surface('spark-'+key)
    return
  }
  const start=rows[0].at, end=rows.at(-1).at
  metrics.forEach(([key],i)=>{
    const plot=surface('spark-'+key)
    if(!plot) return
    const {w,h,c}=plot, values=rows.map(r=>r[key]).filter(finite)
    if (!values.length) return
    const lo=Math.min(...values),hi=Math.max(...values)
    const range=Math.max(hi-lo,key==='age'||key==='npu'?5:1)
    path(c,rows,key,tones[i],t=>3+(w-6)*(t-start)/Math.max(6000,end-start),v=>h/2-(v-(lo+hi)/2)*(h-10)/range,h,2)
  })
}
$('graph').onpointermove=e=>{hover=e.clientX-$('graph').getBoundingClientRect().left;draw()}
$('graph').onpointerleave=()=>{hover=null;draw()}
new ResizeObserver(()=>{draw();drawSparks()}).observe($('plot'))
function renderReadings(r){
  const f=r||{}
  for(const [key,,, ,digits] of metrics) text('k-'+key,fmt(f[key],digits))
  text('f-fps',r?'已完成 '+count(r.completed)+' 帧':'累计完成帧数')
  text('f-hz',r?'已接受 '+count(r.accepted)+' 条':'累计接受结果')
  text('f-age',r?'超龄拒绝 '+count(r.stale)+' 条':'源帧至接受')
  text('f-npu',fmt(f.mhz,0,' MHz'))
  text('temp',fmt(f.temp,1,' °C'))
  text('cpu',fmt(f.cpu,1,'%'))
  text('npu',fmt(f.npu,0,'%'))
  text('mhz',fmt(f.mhz,0,' MHz'))
  const used=f.total>0 && finite(f.available) ? f.total-f.available : null
  text('memory',finite(used)?fmt(used/1048576,2)+' / '+fmt(f.total/1048576,2)+' GiB':'—')
  $('cpuBar').value=f.cpu??0
  $('npuBar').value=f.npu??0
  $('memBar').value=finite(used)?100*used/f.total:0
  for(let i=0;i<4;i++) text('core'+i,fmt(f.cores?.[i],0,'%'))
  for(const [group,p] of [['rec',f.recorder],['det',f.detector]]){
    text(group+'Pid',p?.pid||'—')
    text(group+'Cpu',fmt(p?.cpu,1,'%'))
    text(group+'Rss',mib(p?.rss_kib))
  }
  for(const id of ['ready','lag','age']) text(id,fmt(f[id],2,' ms'))
  text('preroll',!r?'预录 —':f.preroll?'预录就绪':'预录准备中')
  $('preroll').classList.toggle('ok',!!f.preroll)
  text('volume',['未知','可写','空间不足','不可用'][f.volume]||'—')
  $('volume').classList.toggle('alarm',!!r && f.volume!==1)
  text('free',fmt(f.free,0,' MiB'))
  text('recording',!r?'—':f.busy||f.event?'写入中':'未写入')
  const g=r?f.gate:null
  text('admit',g?.allowed==null?'未知':g.allowed?'允许':'禁止')
  $('admit').classList.toggle('alarm',g?.allowed===false)
  text('blocks',g?(g.wanted??'—')+' / '+(g.applied??'—')+(g.mismatch?' 待同步':'')+' · '+fmt(g.seconds,1,' s'):'—')
  text('reasons',g?['积压','写停滞','空间','预录','冷却','写入器'].map((n,i)=>
    (g.blocked[i]?'●':'')+n+' '+(g.counters?.[i]??'—')).join(' · '):'—')
  text('orphans',g?.orphans==null?'—':g.orphans+' / '+g.bytes)
  $('orphans').classList.toggle('alarm',g?.orphans>0)
  text('queue',finite(f.queue)?fmt(f.queue/1024,1,' KiB'):'—')
  text('deliveries',r?count(f.delivery)+' / '+count(f.pending):'—')
  text('mainFps',fmt(f.main?.fps,1,' fps'))
  text('sideFps',fmt(f.side?.fps,1,' fps'))
  text('loss',r?count(f.main?.loss)+' / '+count(f.side?.loss):'—')
  text('gen',count(f.generation))
  text('owner',r?'监督器 '+f.owner+' · 采集轮次 '+f.epoch:'—')
  for(const k of ['gaps','encoder','returns','clients','lagPackets','received','accepted','positive',
    'stale','sealed','failed','errors','retries','refused','skipped']) text(k,count(f[k]))
  const mismatch=f.rejected?.reduce((s,n,i)=>s+(i===1?0:n),0)
  text('mismatch',count(mismatch))
  $('mismatch').classList.toggle('alarm',mismatch>0)
  for(const k of ['gaps','encoder','returns','stale','errors','failed','refused']) $(k).classList.toggle('alarm',f[k]>0)
  // Keep the last complete timing window readable after detaching the probe.
  // The control always follows the current sample, including after auto-stop.
  const active=f.probe?.left>0
  const prior=r && !active && view().findLast(row=>row.probe?.calls>0 && finite(row.probe.run_ms))
  const p=prior ? prior.probe : f.probe
  for(const [k] of phases) text('p-'+k,fmt(p?.[k],2,k==='rga'?'%':' ms'))
  text('probeInfo',prior?'上次 '+clock(prior.at)+' · '+p.calls+' 次推理':
    !active?'按需开启追踪':p.attached?'本窗口 '+p.calls+' 次推理':'探针不可用')
  $('probe').lastElementChild.textContent=active?'停止采样 · '+p.left+' s':'采样 60 秒'
}
function paint(){
  const live=state==='live' && historyRows.length>0
  const r=frozen?.at(-1) || (live?historyRows.at(-1):null)
  const labels={live:'实时更新',waiting:'服务未就绪',offline:'连接中断',stalled:'采集停滞',connecting:'正在连接'}
  $('signal').className=live?frozen?'':'live':state==='connecting'?'':'bad'
  text('status',live&&frozen?'已暂停':labels[state]||'正在连接')
  text('clock',r?clock(r.at):'--:--:--')
  const notes=[]
  if(!live) notes.push(({waiting:'暂未读到 S21 服务快照，正在重试。',offline:'与采集器的连接已中断，正在重连。',stalled:'主路进度已失效，等待采集恢复。'})[state]||'正在通过 SSH 连接采集器。')
  if(frozen && !live) notes.push('画面已冻结在 '+clock(frozen.at(-1).at)+'。')
  else if(!live && historyRows.length) notes.push('曲线保留断开前的历史数据。')
  else if(r && r.health!==1) notes.push('检测进程当前未就绪，结果年龄暂停显示。')
  $('notice').hidden=!notes.length
  text('notice',notes.join(' '))
  $('probe').disabled=!live || !!frozen || requesting
  $('pause').disabled=!frozen && !live
  $('export').disabled=!view().length
  renderReadings(r)
  draw()
  drawSparks()
}
$('pause').onclick=()=>{
  frozen=frozen?null:historyRows.slice()
  $('pause').innerHTML=icon(frozen?'play':'pause')+'<span>'+(frozen?'继续刷新':'暂停刷新')+'</span>'
  hover=null
  paint()
}
$('probe').onclick=async()=>{
  requesting=true
  $('probe').disabled=true
  const action=historyRows.at(-1).probe.left?'stop':'start'
  try {
    const response=await fetch('/probe/'+action,{method:'POST',headers:{'X-RK-Monitor':'local'}})
    if (!response.ok) throw new Error()
    text('probeInfo',action==='start'?'正在开启探针…':'正在停止…')
  } catch { text('probeInfo','请求未成功，请检查连接') }
  finally { setTimeout(()=>{requesting=false;paint()},1400) }
}
$('export').onclick=()=>{
  const all=view(), last=all.at(-1)
  const rows=all.filter(x=>last.at-x.at<=span*1000)
  const columns={
    completed_fps:'fps',accepted_hz:'hz',rate_window_s:'seconds',age_ms:'age',ready_ms:'ready',
    ready_to_accept_ms:'lag',cpu_pct:'cpu',npu_pct:'npu',max_temp_c:'temp',
    completed:'completed',received:'received',accepted:'accepted',hits:'positive',stale:'stale',
    gaps:'gaps',encoder_errors:'encoder',return_errors:'returns',free_mib:'free',
    rtsp_clients:'clients',delivered:'delivery',pending:'pending',queue_bytes:'queue',
    delivery_errors:'errors',seal_failures:'failed',refused:'refused'
  }
  const probeKeys=['calls',...phases.map(([name])=>name),'other_ms']
  const header=['time_utc',...Object.keys(columns),'main_fps','side_fps','main_loss','side_loss',
    ...probeKeys.map(k=>k==='rga'?'rga_pct':'probe_'+k)]
  const csv=[header.join(','),...rows.map(r=>[new Date(r.at).toISOString(),
    ...Object.values(columns).map(k=>r[k]),r.main?.fps,r.side?.fps,r.main?.loss,r.side?.loss,
    ...probeKeys.map(k=>r.probe?.left?r.probe[k]:null)].join(','))].join('\r\n')
  const url=URL.createObjectURL(new Blob([csv],{type:'text/csv;charset=utf-8'}))
  const link=document.createElement('a')
  link.href=url
  link.download='rkcammon-'+last.at+'.csv'
  link.click()
  setTimeout(()=>URL.revokeObjectURL(url),3000)
}
function decorate(r){r.sideFps=r.side?.fps;return r}
const events=new EventSource('/events')
events.addEventListener('history',e=>{
  historyRows=JSON.parse(e.data).map(decorate)
  paint()
})
events.addEventListener('status',e=>{
  state=JSON.parse(e.data)
  if(state!=='live')paint()
})
events.addEventListener('sample',e=>{
  const r=decorate(JSON.parse(e.data))
  const last=historyRows.at(-1)
  if(last && (last.key!==r.key || r.at<=last.at))historyRows=[]
  historyRows.push(r)
  while(historyRows.length>901 || r.at-historyRows[0].at>900000)historyRows.shift()
  lastData=Date.now()
  const resumed=state!=='live'
  state='live'
  if(!frozen || resumed)paint()
})
events.onerror=()=>{state='offline';paint()}
setInterval(()=>{
  if(state==='live' && lastData && Date.now()-lastData>5000){state='offline';paint()}
},1000)
const nav=[...document.querySelectorAll('nav a')]
function section(){
  const bottom=window.scrollY+innerHeight>=document.documentElement.scrollHeight-5
  const index=bottom && window.scrollY>0?(location.hash==='#timing'?1:2):
    $('timing').getBoundingClientRect().top<innerHeight*.45?1:0
  nav.forEach((link,i)=>link.classList.toggle('current',index===i))
}
window.addEventListener('scroll',section,{passive:true})
window.addEventListener('hashchange',section)
select('fps')
paint()
