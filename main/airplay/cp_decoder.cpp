#include "cp_decoder.h"
#include "wels/codec_api.h"
#include <new>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_timer.h"
#include "tab5_recon_queue.h"
namespace {
/* Route OpenH264's own warnings/errors into the ESP log so a dsRefLost cause
 * (frame gap, key frame lost, no refs, ...) is visible without a JTAG. */
void oh_trace(void *ctx, int level, const char *msg)
{
    (void)ctx;
    if (level & WELS_LOG_ERROR) ESP_LOGE("openh264", "%s", msg);
    else if (level & WELS_LOG_WARNING) ESP_LOGW("openh264", "%s", msg);
}
/* Decode timing breakdown, read by the video task's periodic report. */
unsigned g_param_drain_us, g_decode_us, g_post_us, g_param_changes, g_drain_calls;
unsigned g_decode2_us, g_flush_us;
}
#endif
namespace {
constexpr size_t max_parameter_bytes=256;
}
struct cp_decoder {
    ISVCDecoder *codec=nullptr; unsigned width,height; uint8_t *input=nullptr; unsigned ref_err_count=0;
    cp_frame_sink sink=nullptr; void *sink_context=nullptr;
    uint8_t parameters[max_parameter_bytes]; size_t parameter_bytes=0;
};
#ifdef ESP_PLATFORM
namespace {
struct delivery { cp_i420 frame; cp_frame_sink sink; void *context; };
static_assert(sizeof(delivery)<=TAB5_RECON_PAYLOAD_BYTES);
void deliver(const void *payload)
{
    delivery item; memcpy(&item,payload,sizeof(item));
    item.sink(&item.frame,item.context);
}
/* iOS repeats its SPS and PPS before every frame. Upstream leaves a repeat alone,
 * but different ones overwrite what queued reconstruction is reading. */
bool parameters_changed(cp_decoder *d,const uint8_t *p,size_t size)
{
    size_t span=0;
    for(;span+3<size;++span) {
        if(p[span] || p[span+1] || p[span+2]!=1) continue;
        const unsigned type=p[span+3]&31;
        if(type==1 || type==5) break;
    }
    if(span+3>=size) span=size;
    if(span<=1) return false;
    const bool changed=span!=d->parameter_bytes || span>max_parameter_bytes || memcmp(d->parameters,p,span)!=0;
    if(changed) {
        d->parameter_bytes=span;
        if(span<=max_parameter_bytes) memcpy(d->parameters,p,span);
    }
    return changed;
}
}
#endif
void cp_decoder_set_sink(cp_decoder *d,cp_frame_sink sink,void *context)
{
    if(!d) return;
    cp_decoder_wait(d);
    d->sink=sink; d->sink_context=context;
}
void cp_decoder_wait(cp_decoder *d)
{
    (void)d;
#ifdef ESP_PLATFORM
    tab5_recon_drain();
#endif
}
bool cp_decoder_reset(cp_decoder *d)
{
    if(!d) return false;
    cp_decoder_wait(d);
#ifdef ESP_PLATFORM
    tab5_recon_clear_failure();
#endif
    d->parameter_bytes=0;
    d->ref_err_count=0;
    if(d->codec) { d->codec->Uninitialize(); WelsDestroyDecoder(d->codec); d->codec=nullptr; }
    if(WelsCreateDecoder(&d->codec)!=0 || !d->codec) return false;
    int threads=0,trace=WELS_LOG_WARNING;
    WelsTraceCallback cb=oh_trace;
    d->codec->SetOption(DECODER_OPTION_NUM_OF_THREADS,&threads);
    d->codec->SetOption(DECODER_OPTION_TRACE_LEVEL,&trace);
    d->codec->SetOption(DECODER_OPTION_TRACE_CALLBACK,&cb);
    SDecodingParam cfg={}; cfg.sVideoProperty.eVideoBsType=VIDEO_BITSTREAM_AVC;
    cfg.uiTargetDqLayer=255; cfg.sVideoProperty.size=sizeof(cfg.sVideoProperty);
    /* Live iPhone stream occasionally skips encoded frames under NCM backpressure
     * (frame_num gaps -> dsRefLost). Conceal by repeating the last reference frame
     * so a single dropped P-frame does not kill the whole reference chain. */
    cfg.eEcActiveIdc=ERROR_CON_FRAME_COPY;
    if(d->codec->Initialize(&cfg)==0) return true;
    WelsDestroyDecoder(d->codec); d->codec=nullptr; return false;
}
cp_decoder *cp_decoder_create(unsigned w,unsigned h)
{
    if(!w || !h || w>1280 || h>720) return nullptr;
    auto *d=new(std::nothrow) cp_decoder;
    if(!d) return nullptr;
    d->width=w; d->height=h; d->input=static_cast<uint8_t *>(malloc(512*1024+64));
    if(!d->input || !cp_decoder_reset(d)) { cp_decoder_destroy(d); return nullptr; }
    return d;
}
void cp_decoder_destroy(cp_decoder *d)
{
    if(!d) return;
    cp_decoder_wait(d);
#ifdef ESP_PLATFORM
    tab5_recon_clear_failure();
#endif
    if(d->codec) { d->codec->Uninitialize(); WelsDestroyDecoder(d->codec); }
    free(d->input); delete d;
}
cp_decode_result cp_decoder_decode(cp_decoder *d,const uint8_t *data,size_t size,uint64_t pts,cp_i420 *frame)
{
    if(frame) memset(frame,0,sizeof(*frame));
    if(!d || !d->codec || !data || !size || size>512*1024 || !frame) return CP_DECODE_ERROR;
#ifdef ESP_PLATFORM
    if(tab5_recon_failed()) {
#ifdef ESP_PLATFORM
        ESP_LOGW("cp_decoder","recon queue failed");
#endif
        return CP_DECODE_ERROR;
    }
    if(parameters_changed(d,data,size)) {
        int64_t t0=esp_timer_get_time();
        tab5_recon_drain();
        g_param_drain_us+=(unsigned)(esp_timer_get_time()-t0);
        g_param_changes++; g_drain_calls++;
    }
#endif
    memcpy(d->input,data,size); memset(d->input+size,0,64);
    uint8_t *planes[3]={}; SBufferInfo info={}; info.uiInBsTimeStamp=pts;
#ifdef ESP_PLATFORM
    int64_t t_dec0=esp_timer_get_time();
#endif
    int rc=d->codec->DecodeFrame2(d->input,static_cast<int>(size),planes,&info);
#ifdef ESP_PLATFORM
    int64_t t1=esp_timer_get_time();
    g_decode_us+=(unsigned)(t1-t_dec0);
    const bool was_buf1=info.iBufferStatus!=0;
#endif
    if(!info.iBufferStatus && rc==dsErrorFree) rc|=d->codec->DecodeFrame2(nullptr,0,planes,&info);
#ifdef ESP_PLATFORM
    int64_t t2=esp_timer_get_time();
    g_decode2_us+=(unsigned)(t2-t1);
#endif
    if(!info.iBufferStatus && rc==dsErrorFree) rc|=d->codec->FlushFrame(planes,&info);
#ifdef ESP_PLATFORM
    g_flush_us+=(unsigned)(esp_timer_get_time()-t2);
    if(t2-t1>5000 || (esp_timer_get_time()-t2)>5000) {
        static unsigned s_slow=0;
        if(s_slow++<20)
            ESP_LOGW("cp_decoder","slow: d1=%d buf1=%d d2=%d d3=%d size=%u",
                     (int)(t1-t_dec0),(int)was_buf1,(int)(t2-t1),(int)(esp_timer_get_time()-t2),(unsigned)size);
    }
#endif
    /* With EC enabled, dsRefLost / dsBitstreamError / dsDataErrorConcealed (0x20)
     * and dsDepLayerLost are normal concealment outcomes, not fatal errors: when
     * a frame was produced (iBufferStatus) deliver it, otherwise skip this AU
     * (CP_DECODE_PENDING) and decode the next AU without resetting the stream.
     * Only missing parameter sets, OOM, bad args or unsupported size escalate
     * to CP_DECODE_ERROR (request IDR + decoder reset). */
    const bool recoverable=(rc&(dsNoParamSets|dsOutOfMemory|dsInvalidArgument|
                                dsInitialOptExpected|dsDstBufNeedExpan))==0;
    if(rc==dsErrorFree) d->ref_err_count=0;
    else if((rc&dsRefLost)!=0 && ++d->ref_err_count>6) {
        /* Repeated reference losses without an IDR: concealment alone leaves
         * drifting macroblocks. Escalate once so caller resyncs at a clean IDR. */
        ESP_LOGW("cp_decoder","ref loss persists (%u) -> request IDR",d->ref_err_count);
        return CP_DECODE_ERROR;
    }
    if(rc!=dsErrorFree && !(recoverable && info.iBufferStatus!=0)) {
#ifdef ESP_PLATFORM
        static unsigned s_err_logged=0;
        if(s_err_logged<12 || (s_err_logged%64)==0)
            ESP_LOGW("cp_decoder","DecodeFrame2 rc=%d (ref=%d bse=%d nops=%d oom=%d buf=%d) size=%u pts=%llu%s",
                     rc, (rc&dsRefLost)!=0, (rc&dsBitstreamError)!=0, (rc&dsNoParamSets)!=0,
                     (rc&dsOutOfMemory)!=0, info.iBufferStatus, (unsigned)size,
                     (unsigned long long)pts, recoverable ? " [recoverable]" : "");
        s_err_logged++;
#endif
        return recoverable ? CP_DECODE_PENDING : CP_DECODE_ERROR;
    }
    if(!info.iBufferStatus) return CP_DECODE_PENDING;
    const auto &s=info.UsrData.sSystemBuffer;
    if(s.iWidth<=0 || s.iHeight<=0 || unsigned(s.iWidth)>d->width || unsigned(s.iHeight)>d->height) {
#ifdef ESP_PLATFORM
        ESP_LOGW("cp_decoder","bad geometry %dx%d size=%u",s.iWidth,s.iHeight,(unsigned)size);
#endif
        return CP_DECODE_ERROR;
    }
    frame->width=s.iWidth; frame->height=s.iHeight; frame->pts=info.uiOutYuvTimeStamp;
    for(unsigned p=0;p<3;++p) {
        frame->planes[p]=planes[p]; frame->stride[p]=s.iStride[p?1:0];
        if(!planes[p] || frame->stride[p]<int(p?(frame->width+1)/2:frame->width)) return CP_DECODE_ERROR;
    }
#ifdef ESP_PLATFORM
    if(d->sink) {
        const delivery item={*frame,d->sink,d->sink_context};
        int64_t t0=esp_timer_get_time();
        const bool posted=tab5_recon_post(deliver,&item,sizeof(item));
        g_post_us+=(unsigned)(esp_timer_get_time()-t0);
        if(posted) return CP_DECODE_FRAME;
    }
    tab5_recon_drain();
#endif
    if(d->sink) d->sink(frame,d->sink_context);
    return CP_DECODE_FRAME;
}
#ifdef ESP_PLATFORM
/* Diagnostics: decode-time breakdown since the last call, in microseconds. */
void cp_decoder_get_timing(unsigned *param_drain_us,unsigned *decode_us,unsigned *post_us,
                           unsigned *param_changes,unsigned *drain_calls,unsigned *recon_wait_us)
{
    if(param_drain_us) *param_drain_us=g_param_drain_us;
    if(decode_us) *decode_us=g_decode_us;
    if(post_us) *post_us=g_post_us;
    if(param_changes) *param_changes=g_param_changes;
    if(drain_calls) *drain_calls=g_drain_calls;
    if(recon_wait_us) *recon_wait_us=tab5_recon_wait_us();
    g_param_drain_us=g_decode_us=g_post_us=0;
    g_decode2_us=g_flush_us=0;
    g_param_changes=g_drain_calls=0;
}
void cp_decoder_get_tail_timing(unsigned *decode2_us,unsigned *flush_us)
{
    if(decode2_us) *decode2_us=g_decode2_us;
    if(flush_us) *flush_us=g_flush_us;
    g_decode2_us=g_flush_us=0;
}
void cp_decoder_get_recon_timing(unsigned *recon_work_us,unsigned *stage_wait_us)
{
    if(recon_work_us) *recon_work_us=tab5_recon_work_us();
    if(stage_wait_us) *stage_wait_us=tab5_recon_stage_wait_us();
}
#endif
