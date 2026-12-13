// Keep the recorder, ISP and detector clocks separate. Never derive a frame
// age from the interval between two monitor reads.
const valid = value => Number.isFinite(value) && value >= 0
const round = n => valid(n) ? +n.toFixed(2) : null

// Admission is independent of capture health and of an already open segment.
export function admission(s,f,volume) {
  const mask=v=>Number.isInteger(v)&&v>=0&&v<=3
  const count=v=>Number.isSafeInteger(v)&&v>=0
  const known=mask(s.admission)&&mask(f.admission)
  const flags=known?s.admission|f.admission:0
  const blocked=[flags&1,flags&2,volume>1,f.preroll_ready===0,f.cooldown===1,f.throttled===1]
  const complete=known && volume===1 && f.preroll_ready===1 && f.cooldown===0 && f.throttled===0
  const counts=f.open_reject
  return {wanted:mask(s.admission)?s.admission:null,applied:mask(f.admission)?f.admission:null,
    mismatch:known&&s.admission!==f.admission,
    allowed:blocked.some(Boolean)?false:complete?true:null,blocked:blocked.map(Boolean),
    seconds:count(s.blocked_ms)?s.blocked_ms/1000:null,
    counters:Array.isArray(counts)&&counts.length===6&&counts.every(count)?counts:null,
    orphans:count(s.orphans)?s.orphans:null,bytes:count(s.orphan_bytes)?s.orphan_bytes:null}
}

export class Samples {
  recent = []
  reset() { this.recent = [] }

  decode(line, at = Date.now()) {
    // Instance IDs are uint64, not JS numbers. Keep their decimal spelling.
    const s = JSON.parse(line.replace(/"instance":(\d+)/, '"instance":"$1"'))
    if (s.unavailable) { this.reset(); return {state:'waiting'} }
    const {frame:f,host:h} = s
    if (![2,3].includes(s.schema_version) || !s.instance || !f || !h?.probe ||
        !Array.isArray(h.cores) || !Array.isArray(f.reject) ||
        ![s.now_ns, f.sent_ns, f.serial, f.completed, f.accepted, f.received, f.stale].every(valid) ||
        f.received < f.accepted || f.sent_ns > s.now_ns || f.stale !== f.reject[1])
      throw new Error('incompatible monitor record')
    if (s.closing || f.phase !== 2 || !f.serial || !f.complete_ns ||
        f.complete_ns > f.sent_ns || s.now_ns - f.complete_ns > 2e9) {
      this.reset()
      return {state:'stalled'}
    }
    const key = [s.instance, s.recorder, f.epoch, f.generation].join('/')
    const last = this.recent.at(-1)
    if (last && (last.key !== key || f.sent_ns <= last.sent || f.serial <= last.serial ||
        f.sent_ns-last.sent > 3e9 || f.accepted < last.accepted || f.completed < last.completed))
      this.reset()
    this.recent = this.recent.filter(x => f.sent_ns-x.sent <= 5.5e9)
    const base = this.recent[0]
    const seconds = base ? (f.sent_ns-base.sent)/1e9 : 0
    const fps = seconds >= .4 ? round((f.completed-base.completed)/seconds) : null
    const hz = seconds >= .4 ? round((f.accepted-base.accepted)/seconds) : null
    this.recent.push({key, serial:f.serial, sent:f.sent_ns, accepted:f.accepted, completed:f.completed})
    const a = f.result_age
    if (a && (![a.src_to_accept_ns,a.src_to_ready_ns,a.ready_to_accept_ns].every(valid) ||
        a.src_to_accept_ns !== a.src_to_ready_ns + a.ready_to_accept_ns ||
        a.src_to_accept_ns > 200000000 || a.accept_ns !== f.valid_ns))
      throw new Error('inconsistent age')
    const age = a && f.health === 1 && f.valid_ns <= f.sent_ns && s.now_ns-f.valid_ns <= 2e9 ? a : null
    const volumeFresh = f.volume_sample_ms > 0 && Math.abs(s.now_ns/1e6 - f.volume_sample_ms) <= 20000
    return {state:'live', sample:{
      gate:admission(s,f,volumeFresh ? f.volume_state : 0),
      at, key, owner:s.owner, pid:s.recorder, epoch:f.epoch, generation:f.generation,
      fps, hz, seconds:round(seconds), completed:f.completed, received:f.received,
      accepted:f.accepted, positive:f.positive, stale:f.stale, rejected:f.reject, gaps:f.gaps,
      ready:age ? round(age.src_to_ready_ns/1e6) : null,
      lag:age ? round(age.ready_to_accept_ns/1e6) : null,
      age:age ? round(age.src_to_accept_ns/1e6) : null,
      cpu:round(h.cpu), cores:h.cores.map(round), npu:round(h.npu), mhz:h.npu_mhz,
      temp:valid(s.max_temp_mc) ? round(s.max_temp_mc/1000) : null,
      total:h.total_kib, available:h.available_kib, recorder:h.recorder, detector:h.detector,
      main:h.rkisp_mainpath, side:h.rkisp_selfpath, probe:h.probe,
      clients:f.clients, skipped:f.skipped, lagPackets:f.lag_packets,
      preroll:!!f.preroll_ready, free:volumeFresh && valid(f.free_mb) ? f.free_mb : null,
      volume:volumeFresh ? f.volume_state : 0, queue:f.queue_bytes, peak:f.queue_peak,
      busy:!!f.busy, event:f.event, health:f.health, sealed:f.sealed, failed:f.failed,
      delivery:s.delivered, pending:s.pending, errors:s.errors, retries:s.retries,
      refused:f.refused, encoder:f.encoder_failures, returns:f.return_failures, recovery:f.recovery_count
    }}
  }
}
