/* Exercise production finish_batch through SDK interfaces, no device fds. */
#include "../../src/recorder/dispatch.h"
#include "../../tools/evrec_metrics.h"
#include <assert.h>

static struct recorder_media media;
#define cap (media.capture)
#define encoder (media.codec)
static struct frame_batch pending_frame;
static struct evm_context metrics;
static struct preroll g_history;
static const size_t ring_limit=64u<<20;
static int push(struct rec packet, unsigned fps)
{
    return preroll_push(&g_history,packet,ring_limit,fps);
}

enum fault { BAD_TASK, BAD_FRAME, BAD_PTS, BAD_BUFFER, TIMEOUT, BAD_QBUF, GOOD, COPY };
static enum fault fault;
static int task_a, task_b, frame_a, frame_b, input_a, input_b;
static unsigned qbufs, previews, destroyed, dequeues;

static unsigned fields;
size_t mpp_buffer_get_size_with_caller(MppBuffer buffer, const char *caller)
{
    assert(caller && (buffer==(MppBuffer)&input_a || buffer==(MppBuffer)&input_b));
    return buffer==(MppBuffer)&input_a ? 1080*2048*3/2 : 1080*2048*3/2-1;
}
MPP_RET mpp_frame_init(MppFrame *frame)
{
    assert(!*frame);
    *frame=(MppFrame)&frame_a;
    return MPP_OK;
}
void mpp_frame_set_width(MppFrame frame, RK_U32 w)
{ assert(frame==(MppFrame)&frame_a && w==1920); fields |= 1; }
void mpp_frame_set_height(MppFrame frame, RK_U32 h)
{ assert(frame==(MppFrame)&frame_a && h==1080); fields |= 2; }
void mpp_frame_set_hor_stride(MppFrame frame, RK_U32 stride)
{ assert(frame==(MppFrame)&frame_a && stride==2048); fields |= 4; }
void mpp_frame_set_ver_stride(MppFrame frame, RK_U32 stride)
{ assert(frame==(MppFrame)&frame_a && stride==1080); fields |= 8; }
void mpp_frame_set_fmt(MppFrame frame, MppFrameFormat fmt)
{ assert(frame==(MppFrame)&frame_a && fmt==MPP_FMT_YUV420SP); fields |= 16; }
void mpp_frame_set_buffer(MppFrame frame, MppBuffer input)
{ assert(frame==(MppFrame)&frame_a && input==(MppBuffer)&input_a); fields |= 32; }
void mpp_frame_set_pts(MppFrame frame, RK_S64 pts)
{ assert(frame==(MppFrame)&frame_a && pts==900); fields |= 64; }

static MPP_RET mock_poll(MppCtx ctx, MppPortType port, MppPollType timeout)
{
    assert(!ctx && port==MPP_PORT_INPUT && (int)timeout>0);
    return fault==TIMEOUT ? MPP_NOK : MPP_OK;
}
static MPP_RET mock_dequeue(MppCtx ctx, MppPortType port, MppTask *task)
{
    assert(!ctx && port==MPP_PORT_INPUT);
    *task=(MppTask)((fault==BAD_TASK || !dequeues++) ? &task_b : &task_a);
    return MPP_OK;
}
MPP_RET mpp_task_meta_get_frame(MppTask task, MppMetaKey key, MppFrame *frame)
{
    assert(task==(MppTask)&task_a && key==KEY_INPUT_FRAME);
    *frame=(MppFrame)(fault==BAD_FRAME ? &frame_b : &frame_a);
    return MPP_OK;
}
RK_S64 mpp_frame_get_pts(const MppFrame frame)
{
    assert(frame==(MppFrame)&frame_a);
    return fault==BAD_PTS ? 901 : 900;
}
MppBuffer mpp_frame_get_buffer(const MppFrame frame)
{
    assert(frame==(MppFrame)&frame_a);
    return (MppBuffer)(fault==BAD_BUFFER ? &input_b : &input_a);
}
MPP_RET mpp_frame_deinit(MppFrame *frame)
{
    assert(*frame==(MppFrame)&frame_a && !destroyed++);
    *frame=NULL;
    return MPP_OK;
}
int mpp_buffer_get_fd_with_caller(MppBuffer buffer,const char *caller)
{
    assert(buffer==(MppBuffer)&input_a && caller);
    return 54;
}
static int queue(int fd, unsigned long cmd, void *arg)
{
    struct v4l2_buffer *b=arg;
    assert(fd==45 && cmd==VIDIOC_QBUF && b->index==2 && !qbufs++);
    assert(!previews && !g_history.count && (fault==COPY || destroyed==1));
    return fault==BAD_QBUF ? -1 : 0;
}
void pkb_push(const unsigned char *p,int len,unsigned seq,int key,uint64_t ns)
{
    assert(qbufs==1 && cap.slots[2].owner==DRIVER && g_history.count==(int)previews+1);
    assert(len==1 && seq==20 && key==(previews==0) && ns==1234 && *p==17+previews);
    ++previews;
}

static void scenario(enum fault f)
{
    static MppApi api={.poll=mock_poll,.dequeue=mock_dequeue};
    fault=f;
    destroyed=dequeues=previews=qbufs=0;
    int g_input_dmabuf=f!=COPY;
    cap=(struct capture_session){.fd=45,.nbufs=4,.dmabuf=g_input_dmabuf,.io=queue,.required=8};
    cap.map[2]=&input_a;
    cap.input[2]=(MppBuffer)&input_a;
    cap.len[2]=8;
    struct v4l2_plane plane={.length=8,.bytesused=8};
    struct v4l2_buffer b={.type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,.index=4,
                          .length=1,.m.planes=&plane,.sequence=317};
    assert(capture_take(&cap,&b,0)<0);
    b.index=2;
    assert(!capture_take(&cap,&b,0));
    encoder=(struct encoder_session){.mpi=&api};
    if (f==COPY) {
        assert(!capture_requeue(&cap,&b));
    } else {
        assert(!frame_handoff(&cap.slots[2],317));
        assert(capture_requeue(&cap,&b)<0 && !qbufs);
        encoder.submitted_task=(MppTask)&task_a;
        encoder.shared_frame=(MppFrame)&frame_a;
    }
    for (unsigned k=0;k<2;++k) {
        struct rec r={.data=malloc(1),.len=1,.epoch=7,.seq=20,.pkt=k,
                      .driver_seq=317,.media_ns=1234,.key=!k};
        assert(r.data);
        *r.data=17+k;
        assert(!stage_packet(&pending_frame,ring_limit,r,!k));
    }
    assert(!batch_fits(&pending_frame,ring_limit,ring_limit) && !previews && !g_history.count);
    struct evm_row row={0};
    const struct dispatch_target target={&media,&metrics,push};
    enum frame_finish outcome=finish_batch(&pending_frame,&target,7,&b,cap.input[2],900,15,&row);
    assert(!pending_frame.count && !pending_frame.bytes);
    if (f==GOOD || f==COPY) {
        assert(outcome==FINISH_OK && row.completed && previews==2 && qbufs==1);
        assert(g_history.count==2 && preroll_at(&g_history,0)->pkt==0 && preroll_at(&g_history,1)->pkt==1);
        if (f==GOOD) assert(encoder.input_returned==1 && row.returned_ns<=row.qbuf_ns);
        assert(capture_requeue(&cap,&b)<0 && qbufs==1);
    } else {
        assert(!g_history.count && !row.completed && !previews);
        if (f==BAD_QBUF) assert(outcome==FINISH_QBUF && qbufs==1 && destroyed==1 && !row.qbuf_ns);
        else assert(outcome==FINISH_INPUT && !qbufs && !destroyed && !encoder.input_returned);
    }
    printf("case=%d returned=%llu qbuf_attempts=%u completed=%d preview=%u history=%d\n",
           f,encoder.input_returned,qbufs,row.completed,previews,g_history.count);
    preroll_clear(&g_history);
}
int main(void)
{
    struct encoder_session session={.ctx=(MppCtx)&task_a, .width=1920, .height=1080,
                                    .stride=2048, .fsize=1080*2048*3/2};
    MppFrame frame=NULL;
    assert(encoder_prepare(&session,(MppBuffer)&input_b,900,&frame)<0 && !frame && !fields);
    assert(!encoder_prepare(&session,(MppBuffer)&input_a,900,&frame) && fields==127);
    assert(encoder_prepare(&session,(MppBuffer)&input_a,900,&frame)<0);
    assert(!mpp_frame_deinit(&frame));
    puts("PASS reject short input, prepare NV12 1920x1080 stride 2048 pts 900");
    for (int f=BAD_TASK;f<=COPY;++f) scenario(f);
    puts("PASS exact MPP input, no premature/double QBUF, failed return drops both packets, copy and shared paths");
    return 0;
}
