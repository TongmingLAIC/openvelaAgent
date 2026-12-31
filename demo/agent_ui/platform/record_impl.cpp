/*
 * system.record: streaming microphone capture for demo/agent_ui.
 *
 * The demo's @system.record is a frame API (onframerecorded) that differs from
 * the file based recorder in openvela's media framework, so this feature talks
 * to the NuttX audio capture device (/dev/audio/pcm0c) directly with the
 * buffer-queue protocol nxrecorder uses: configure the stream, allocate and
 * enqueue buffers, start, then collect filled buffers through the device's
 * message queue. Each filled buffer is handed to the feature loop through a
 * uv_async and delivered to the page as onframerecorded({frameBuffer,
 * isLastFrame}); an empty last frame ends the recording when stop() is called,
 * the duration elapses or the capture fails.
 *
 * Lifetime: the feature's proto data owns a shared_ptr<RecordState>; the
 * capture thread and the uv_async hold further references, so a recording
 * that is still running when the page goes away finishes and tears itself
 * down on the feature loop.
 */

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include <nuttx/audio/audio.h>

#include "feature_context.h"
#include "feature_exports.h"
#include "feature_log.h"
#include "uv.h"
#include "record.h"

namespace {

const char* const kCaptureDev = "/dev/audio/pcm0c";
constexpr int kMaxBuffers = 8;
constexpr size_t kCaptureStack = 16384;
constexpr int kDefaultFrameSize = 1920; /* 60 ms of 16 kHz 16-bit mono */

int64_t nowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

bool valid(FeatureInstanceHandle feature, FtCallbackId cid)
{
    return cid && FeatureCheckCallbackId(feature, cid);
}

using StatePtr = std::shared_ptr<struct RecordState>;

struct Capture {
    int fd = -1;
    mqd_t mq = (mqd_t)-1;
    char mqname[32] = { 0 };
    FAR struct ap_buffer_s* bufs[kMaxBuffers] = { nullptr };
    int nbufs = 0;
};

struct RecordState {
    uv_async_t async;
    uv_loop_t* loop = nullptr;
    FeatureInstanceHandle handle = nullptr; /* dup'ed instance that receives frames */
    FtCallbackId onFrame = 0;
    int frameSize = kDefaultFrameSize;
    int sampleRate = 16000;
    int durationMs = 0;
    std::atomic<bool> stopReq { false };
    std::atomic<bool> active { false };
    std::mutex mtx;
    std::deque<std::vector<uint8_t>> queue;
    bool lastQueued = false;
};

/* The proto slot holds the owning reference. */
StatePtr* protoSlot(FeatureInstanceHandle handle)
{
    return static_cast<StatePtr*>(FeatureGetProtoData(FeatureGetProtoHandle(handle)));
}

/* Hand an empty buffer back to the driver; it comes back filled through the
 * message queue (AUDIO_MSG_DEQUEUE). Same convention as nxrecorder. */
int captureEnqueue(Capture& c, FAR struct ap_buffer_s* buf)
{
    struct audio_buf_desc_s desc;
    memset(&desc, 0, sizeof(desc));
    desc.numbytes = buf->nmaxbytes;
    desc.u.buffer = buf;
    return ioctl(c.fd, AUDIOIOC_ENQUEUEBUFFER, (uintptr_t)&desc);
}

bool captureOpen(Capture& c, int rate)
{
    c.fd = open(kCaptureDev, O_RDWR | O_CLOEXEC);
    if (c.fd < 0) {
        FEATURE_LOG_ERROR("[record] open %s failed: %d", kCaptureDev, errno);
        return false;
    }
    struct audio_caps_s caps;
    memset(&caps, 0, sizeof(caps));
    caps.ac_type = AUDIO_TYPE_INPUT;
    caps.ac_channels = 1;
    caps.ac_controls.hw[0] = rate;
    caps.ac_controls.b[3] = (uint8_t)(rate >> 16);
    caps.ac_controls.b[2] = 16; /* bits per sample */
    if (ioctl(c.fd, AUDIOIOC_CONFIGURE, (uintptr_t)&caps) < 0) {
        FEATURE_LOG_WARN("[record] configure %d Hz failed: %d (driver defaults apply)", rate, errno);
    }

    struct ap_buffer_info_s info;
    memset(&info, 0, sizeof(info));
    if (ioctl(c.fd, AUDIOIOC_GETBUFFERINFO, (uintptr_t)&info) != OK || info.nbuffers < 1) {
        info.buffer_size = 1920;
        info.nbuffers = 4;
    }
    if (info.nbuffers > kMaxBuffers) {
        info.nbuffers = kMaxBuffers;
    }

    struct mq_attr attr;
    attr.mq_maxmsg = info.nbuffers + 8;
    attr.mq_msgsize = sizeof(struct audio_msg_s);
    attr.mq_curmsgs = 0;
    attr.mq_flags = 0;
    snprintf(c.mqname, sizeof(c.mqname), "/tmp/qarec%0lx", (unsigned long)(uintptr_t)&c);
    c.mq = mq_open(c.mqname, O_RDWR | O_CREAT, 0644, &attr);
    if (c.mq == (mqd_t)-1) {
        FEATURE_LOG_ERROR("[record] mq_open failed: %d", errno);
        return false;
    }
    if (ioctl(c.fd, AUDIOIOC_REGISTERMQ, (uintptr_t)c.mq) < 0) {
        FEATURE_LOG_ERROR("[record] register mq failed: %d", errno);
        return false;
    }
    for (int i = 0; i < info.nbuffers; i++) {
        struct audio_buf_desc_s desc;
        memset(&desc, 0, sizeof(desc));
        desc.numbytes = info.buffer_size;
        desc.u.pbuffer = &c.bufs[i];
        if (ioctl(c.fd, AUDIOIOC_ALLOCBUFFER, (uintptr_t)&desc) != (int)sizeof(desc)) {
            FEATURE_LOG_ERROR("[record] alloc buffer %d failed", i);
            return false;
        }
        c.nbufs++;
    }
    for (int i = 0; i < c.nbufs; i++) {
        if (captureEnqueue(c, c.bufs[i]) < 0) {
            FEATURE_LOG_ERROR("[record] enqueue buffer %d failed: %d", i, errno);
            return false;
        }
    }
    if (ioctl(c.fd, AUDIOIOC_START, 0) < 0) {
        FEATURE_LOG_ERROR("[record] start failed: %d", errno);
        return false;
    }
    FEATURE_LOG_INFO("[record] capturing %d Hz, %d buffers x %u bytes", rate, c.nbufs,
        (unsigned)info.buffer_size);
    return true;
}

void captureClose(Capture& c)
{
    if (c.fd >= 0) {
        ioctl(c.fd, AUDIOIOC_STOP, 0);
        for (int i = 0; i < c.nbufs; i++) {
            struct audio_buf_desc_s desc;
            memset(&desc, 0, sizeof(desc));
            desc.u.buffer = c.bufs[i];
            ioctl(c.fd, AUDIOIOC_FREEBUFFER, (uintptr_t)&desc);
        }
        if (c.mq != (mqd_t)-1) {
            ioctl(c.fd, AUDIOIOC_UNREGISTERMQ, (uintptr_t)c.mq);
        }
        close(c.fd);
    }
    if (c.mq != (mqd_t)-1) {
        mq_close(c.mq);
        mq_unlink(c.mqname);
    }
}

void* capture_thread(void* arg)
{
    StatePtr* holder = static_cast<StatePtr*>(arg);
    StatePtr st = *holder;
    delete holder;

    Capture cap;
    const int64_t deadline = st->durationMs > 0 ? nowMs() + st->durationMs : 0;
    if (captureOpen(cap, st->sampleRate > 0 ? st->sampleRate : 16000)) {
    for (;;) {
        struct audio_msg_s msg;
        unsigned prio = 0;
        struct timespec to;
        clock_gettime(CLOCK_REALTIME, &to);
        to.tv_nsec += 500 * 1000000;
        if (to.tv_nsec >= 1000000000) {
            to.tv_sec++;
            to.tv_nsec -= 1000000000;
        }
        /* Poll the queue so stop() and the duration are honoured even when the
         * device delivers no buffers (no host microphone behind virtio-snd). */
        ssize_t n = mq_timedreceive(cap.mq, (FAR char*)&msg, sizeof(msg), &prio, &to);
        if (n != (ssize_t)sizeof(msg)) {
            if (st->stopReq || (deadline && nowMs() > deadline)) {
                break;
            }
            continue;
        }
        if (msg.msg_id == AUDIO_MSG_DEQUEUE) {
            FAR struct ap_buffer_s* buf = (FAR struct ap_buffer_s*)msg.u.ptr;
            if (buf && buf->nbytes > 0) {
                std::lock_guard<std::mutex> lock(st->mtx);
                st->queue.emplace_back(buf->samp, buf->samp + buf->nbytes);
            }
            uv_async_send(&st->async);
            if (st->stopReq || (deadline && nowMs() > deadline)) {
                break;
            }
            if (captureEnqueue(cap, buf) < 0) {
                FEATURE_LOG_ERROR("[record] re-enqueue failed: %d", errno);
                break;
            }
        } else if (msg.msg_id == AUDIO_MSG_COMPLETE || msg.msg_id == AUDIO_MSG_STOP) {
            break;
        }
    }
    }
    captureClose(cap);
    {
        std::lock_guard<std::mutex> lock(st->mtx);
        st->queue.emplace_back(); /* empty frame marks the end of the recording */
        st->lastQueued = true;
    }
    uv_async_send(&st->async);
    return nullptr;
}

void close_async(uv_handle_t* handle)
{
    delete static_cast<StatePtr*>(handle->data); /* drops the async's reference */
}

void frames_ready(uv_async_t* async)
{
    RecordState* st = static_cast<StatePtr*>(async->data)->get();
    std::deque<std::vector<uint8_t>> frames;
    bool last = false;
    {
        std::lock_guard<std::mutex> lock(st->mtx);
        frames.swap(st->queue);
        last = st->lastQueued;
        st->lastQueued = false;
    }
    const bool detached = FeatureInstanceIsDetached(st->handle);
    ft_context_ref ctx = detached ? nullptr : FeatureGetContext(st->handle);
    while (!frames.empty()) {
        std::vector<uint8_t>& frame = frames.front();
        const bool isLast = last && frames.size() == 1;
        frames.pop_front();
        if (detached || !ctx || !valid(st->handle, st->onFrame)) {
            continue;
        }
        system_record_FrameData* data = system_recordMallocFrameData();
        if (!data) {
            continue;
        }
        static const uint8_t empty = 0;
        ft_value_t value = ft_from_typed_buffer(ctx, frame.empty() ? const_cast<uint8_t*>(&empty) : frame.data(),
            (uint32_t)frame.size(), FT_Uint8Array);
        data->frameBuffer = (ft_value_t*)FeatureMalloc(sizeof(ft_value_t), FT_ANY_REF);
        if (data->frameBuffer) {
            *(data->frameBuffer) = value;
        }
        data->isLastFrame = isLast;
        system_record_on_frame_cb_invoke(st->handle, st->onFrame, data);
        if (data->frameBuffer) {
            ft_free_value(ctx, *data->frameBuffer);
        }
        FeatureFreeValue(data);
    }
    if (!last) {
        if (detached) {
            st->stopReq = true; /* let the thread finish, then tear down */
        }
        return;
    }
    FEATURE_LOG_INFO("[record] recording finished");
    st->active = false;
    FeatureFreeInstanceHandle(st->handle);
    st->handle = nullptr;
    uv_close((uv_handle_t*)async, close_async);
}

} // namespace

void system_record_wrap_start(FeatureInstanceHandle feature, AppendData adata,
    system_record_StartParam* param)
{
    StatePtr* slot = protoSlot(feature);
    if (!slot || !*slot) {
        return;
    }
    RecordState* st = slot->get();
    if (st->active) {
        if (valid(feature, param->fail)) {
            system_record_fail_cb_invoke(feature, param->fail, "already recording", 200);
        }
        return;
    }
    st->loop = FeatureGetUVLoop(FeatureGetManagerHandleFromInstance(feature));
    st->frameSize = param->frameSize > 0 ? param->frameSize : kDefaultFrameSize;
    st->sampleRate = param->sampleRate > 0 ? param->sampleRate : 16000;
    st->durationMs = param->duration;
    st->stopReq = false;
    st->active = true;
    st->handle = FeatureDupInstanceHandle(feature);
    uv_async_init(st->loop, &st->async, frames_ready);
    /* One reference for the async handle, one for the thread. */
    st->async.data = new StatePtr(*slot);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kCaptureStack);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    StatePtr* threadArg = new StatePtr(*slot);
    if (pthread_create(&thread, &attr, capture_thread, threadArg) != 0) {
        pthread_attr_destroy(&attr);
        delete threadArg;
        st->active = false;
        FeatureFreeInstanceHandle(st->handle);
        uv_close((uv_handle_t*)&st->async, close_async);
        if (valid(feature, param->fail)) {
            system_record_fail_cb_invoke(feature, param->fail, "cannot start capture thread", 201);
        }
        return;
    }
    pthread_attr_destroy(&attr);
    if (valid(feature, param->success)) {
        system_record_succ_cb_invoke(feature, param->success);
    }
    if (param->success) {
        FeatureRemoveCallback(feature, param->success);
    }
    if (param->fail) {
        FeatureRemoveCallback(feature, param->fail);
    }
}

void system_record_wrap_stop(FeatureInstanceHandle feature, AppendData adata)
{
    StatePtr* slot = protoSlot(feature);
    if (slot && *slot) {
        (*slot)->stopReq = true;
    }
}

void system_record_set_onframerecorded(FeatureInstanceHandle feature, AppendData adata,
    FtCallbackId onframerecorded)
{
    StatePtr* slot = protoSlot(feature);
    if (slot && *slot) {
        (*slot)->onFrame = onframerecorded;
    }
}

void system_record_onRegister(const char* feature_name)
{
    (void)feature_name;
}

void system_record_onCreate(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    FeatureSetProtoData(handle, new StatePtr(new RecordState()));
}

void system_record_onRequired(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    (void)handle;
}

void system_record_onDetached(FeatureRuntimeContext ctx, FeatureInstanceHandle handle)
{
    (void)ctx;
    AppendData none = {};
    system_record_wrap_stop(handle, none);
}

void system_record_onDestroy(FeatureRuntimeContext ctx, FeatureProtoHandle handle)
{
    (void)ctx;
    StatePtr* slot = static_cast<StatePtr*>(FeatureGetProtoData(handle));
    if (!slot) {
        return;
    }
    (*slot)->stopReq = true; /* a running recording tears itself down on the loop */
    delete slot;
}

void system_record_onUnregister(const char* feature_name)
{
    (void)feature_name;
}
