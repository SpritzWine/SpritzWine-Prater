/* Whole-clip Media Session regression with non-rendering A/V grabbers. */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mferror.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#define HNS 10000000LL
#define PLAY_TIMEOUT_MS 80000
#define RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)
#define CHECK(expr) do { hr = (expr); if (FAILED(hr)) { print_hr(#expr, hr); goto cleanup; } } while (0)

static void print_hr(const char *what, HRESULT hr)
{
    fprintf(stderr, "FAIL %s hr=0x%08lx\n", what, (unsigned long)hr);
}

static HRESULT event_status(IMFMediaEvent *event)
{
    HRESULT hr, status;
    hr = IMFMediaEvent_GetStatus(event, &status);
    return SUCCEEDED(hr) ? status : hr;
}

static HRESULT wait_event(IMFMediaSession *session, MediaEventType wanted, DWORD timeout)
{
    ULONGLONG deadline = GetTickCount64() + timeout;
    for (;;)
    {
        IMFMediaEvent *event = NULL;
        MediaEventType type;
        HRESULT hr = IMFMediaSession_GetEvent(session, MF_EVENT_FLAG_NO_WAIT, &event);
        if (hr == MF_E_NO_EVENTS_AVAILABLE)
        {
            if (GetTickCount64() >= deadline) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            Sleep(10);
            continue;
        }
        if (FAILED(hr)) { print_hr("GetEvent", hr); return hr; }
        hr = IMFMediaEvent_GetType(event, &type);
        if (FAILED(hr)) { RELEASE(event); print_hr("event type", hr); return hr; }
        if (type == wanted)
        {
            hr = event_status(event);
            RELEASE(event);
            if (FAILED(hr)) print_hr("requested event status", hr);
            return hr;
        }
        if (type == MEError || type == MESessionEnded ||
            (type == MESessionClosed && wanted != MESessionClosed))
        {
            hr = event_status(event);
            fprintf(stderr, "FAIL unexpected event %d status=0x%08lx wanted=%d\n",
                    (int)type, (unsigned long)hr, (int)wanted);
            RELEASE(event);
            return FAILED(hr) ? hr : MF_E_UNEXPECTED;
        }
        RELEASE(event);
    }
}

typedef struct Fixture {
    UINT64 duration;
    UINT32 width, height, frame_num, frame_den, channels, rate;
} Fixture;

typedef struct StreamStats {
    UINT64 count, bad, regressions;
    LONGLONG first, previous, end;
    int have;
} StreamStats;

typedef struct VideoStats {
    StreamStats stream;
    UINT64 nonblack, changed, previous_hash;
} VideoStats;

typedef struct AudioStats {
    StreamStats stream;
    UINT64 nonzero, audible;
    int peak;
    double squares;
} AudioStats;

typedef struct Grabber {
    IMFSampleGrabberSinkCallback iface;
    LONG refs;
    CRITICAL_SECTION lock;
    int stopping;
    Fixture fixture;
    VideoStats video;
    AudioStats audio;
} Grabber;

static HRESULT STDMETHODCALLTYPE grabber_query(IMFSampleGrabberSinkCallback *iface,
                                                REFIID iid, void **out)
{
    Grabber *g = (Grabber *)iface;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(iid, &IID_IUnknown) && !IsEqualGUID(iid, &IID_IMFClockStateSink) &&
        !IsEqualGUID(iid, &IID_IMFSampleGrabberSinkCallback)) return E_NOINTERFACE;
    *out = iface;
    InterlockedIncrement(&g->refs);
    return S_OK;
}

static ULONG STDMETHODCALLTYPE grabber_addref(IMFSampleGrabberSinkCallback *iface)
{
    return InterlockedIncrement(&((Grabber *)iface)->refs);
}

static ULONG STDMETHODCALLTYPE grabber_release(IMFSampleGrabberSinkCallback *iface)
{
    Grabber *g = (Grabber *)iface;
    LONG refs = InterlockedDecrement(&g->refs);
    if (!refs) { DeleteCriticalSection(&g->lock); free(g); }
    return refs;
}

static HRESULT STDMETHODCALLTYPE clock_start(IMFSampleGrabberSinkCallback *iface,
                                              MFTIME time, LONGLONG offset)
{
    (void)iface; (void)time; (void)offset; return S_OK;
}
static HRESULT STDMETHODCALLTYPE clock_stop(IMFSampleGrabberSinkCallback *iface, MFTIME time)
{
    (void)iface; (void)time; return S_OK;
}
static HRESULT STDMETHODCALLTYPE clock_pause(IMFSampleGrabberSinkCallback *iface, MFTIME time)
{
    (void)iface; (void)time; return S_OK;
}
static HRESULT STDMETHODCALLTYPE clock_restart(IMFSampleGrabberSinkCallback *iface, MFTIME time)
{
    (void)iface; (void)time; return S_OK;
}
static HRESULT STDMETHODCALLTYPE clock_rate(IMFSampleGrabberSinkCallback *iface,
                                             MFTIME time, float rate)
{
    (void)iface; (void)time; (void)rate; return S_OK;
}
static HRESULT STDMETHODCALLTYPE set_clock(IMFSampleGrabberSinkCallback *iface,
                                            IMFPresentationClock *clock)
{
    (void)iface; (void)clock; return S_OK;
}

static void add_timing(StreamStats *s, LONGLONG time, LONGLONG duration, int strict)
{
    if (duration <= 0) s->bad++;
    if (!s->have)
    {
        s->first = time;
        s->end = time + duration;
        s->have = 1;
    }
    else
    {
        if (strict ? time <= s->previous : time < s->previous) s->regressions++;
        if (time + duration > s->end) s->end = time + duration;
    }
    s->previous = time;
}

static HRESULT STDMETHODCALLTYPE grabber_sample(IMFSampleGrabberSinkCallback *iface,
                                                 REFGUID major, DWORD flags,
                                                 LONGLONG time, LONGLONG duration,
                                                 const BYTE *buffer, DWORD size)
{
    Grabber *g = (Grabber *)iface;
    UINT64 hash = 14695981039346656037ULL;
    UINT32 bright = 0, low = 255, high = 0, i;
    int pcm_peak = 0, valid = 0;
    UINT64 nonzero = 0, audible = 0;
    double squares = 0;
    size_t luma = (size_t)g->fixture.width * g->fixture.height;
    int video = IsEqualGUID(major, &MFMediaType_Video);
    int audio = IsEqualGUID(major, &MFMediaType_Audio);
    (void)flags;
    if (!video && !audio) return S_OK;

    if (video && buffer && size >= luma * 3 / 2)
    {
        size_t j;
        for (j = 0; j < luma; j++)
        {
            UINT32 value = buffer[j];
            if (value < low) low = value;
            if (value > high) high = value;
            if (value > 32) bright++;
            hash = (hash ^ value) * 1099511628211ULL;
        }
        valid = 1;
    }
    else if (audio && buffer && g->fixture.channels && size % (g->fixture.channels * 2) == 0)
    {
        for (i = 0; i < size; i += 2)
        {
            int value = (int)(short)(buffer[i] | ((UINT32)buffer[i + 1] << 8));
            int magnitude = value < 0 ? -value : value;
            if (magnitude)
            {
                nonzero++;
                if (magnitude >= 128) audible++;
            }
            if (magnitude > pcm_peak) pcm_peak = magnitude;
            squares += (double)value * value;
        }
        valid = 1;
    }

    EnterCriticalSection(&g->lock);
    if (!g->stopping)
    {
        if (video)
        {
            VideoStats *v = &g->video;
            add_timing(&v->stream, time, duration, 1);
            if (!valid) v->stream.bad++;
            else
            {
                int nonblack = bright >= luma / 100 && high - low >= 16;
                v->stream.count++;
                if (nonblack) v->nonblack++;
                if (nonblack && v->stream.count > 1 && hash != v->previous_hash) v->changed++;
                v->previous_hash = hash;
            }
        }
        else
        {
            AudioStats *a = &g->audio;
            add_timing(&a->stream, time, duration, 0);
            if (!valid) a->stream.bad++;
            else
            {
                a->stream.count += size / 2;
                a->nonzero += nonzero;
                a->audible += audible;
                a->squares += squares;
                if (pcm_peak > a->peak) a->peak = pcm_peak;
            }
        }
    }
    LeaveCriticalSection(&g->lock);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE grabber_shutdown(IMFSampleGrabberSinkCallback *iface)
{
    Grabber *g = (Grabber *)iface;
    EnterCriticalSection(&g->lock);
    g->stopping = 1;
    LeaveCriticalSection(&g->lock);
    return S_OK;
}

static IMFSampleGrabberSinkCallbackVtbl grabber_vtbl = {
    grabber_query, grabber_addref, grabber_release, clock_start, clock_stop,
    clock_pause, clock_restart, clock_rate, set_clock, grabber_sample, grabber_shutdown
};

static HRESULT grabber_new(const Fixture *fixture, Grabber **out)
{
    Grabber *g = calloc(1, sizeof(*g));
    if (!g) return E_OUTOFMEMORY;
    g->iface.lpVtbl = &grabber_vtbl;
    g->refs = 1;
    g->fixture = *fixture;
    InitializeCriticalSection(&g->lock);
    *out = g;
    return S_OK;
}

static void grabber_snapshot(Grabber *g, VideoStats *video, AudioStats *audio)
{
    EnterCriticalSection(&g->lock);
    *video = g->video;
    *audio = g->audio;
    LeaveCriticalSection(&g->lock);
}

static void grabber_stop(Grabber *g)
{
    if (!g) return;
    EnterCriticalSection(&g->lock);
    g->stopping = 1;
    LeaveCriticalSection(&g->lock);
}

static LONGLONG overlap_time(const VideoStats *v, const AudioStats *a)
{
    LONGLONG start, end;
    if (!v->stream.have || !a->stream.have) return 0;
    start = v->stream.first > a->stream.first ? v->stream.first : a->stream.first;
    end = v->stream.end < a->stream.end ? v->stream.end : a->stream.end;
    return end > start ? end - start : 0;
}

static void print_stats(const char *prefix, const VideoStats *v, const AudioStats *a)
{
    fprintf(stderr,
            "%s frames=%llu nonblack=%llu changed=%llu pcm=%llu nonzero=%llu "
            "audible=%llu peak=%d overlap_ms=%lld bad=%llu/%llu regressions=%llu/%llu\n",
            prefix, (unsigned long long)v->stream.count,
            (unsigned long long)v->nonblack, (unsigned long long)v->changed,
            (unsigned long long)a->stream.count, (unsigned long long)a->nonzero,
            (unsigned long long)a->audible, a->peak,
            (long long)(overlap_time(v, a) / 10000),
            (unsigned long long)v->stream.bad, (unsigned long long)a->stream.bad,
            (unsigned long long)v->stream.regressions,
            (unsigned long long)a->stream.regressions);
}

static int validate_whole_clip(const Grabber *g, const VideoStats *v, const AudioStats *a)
{
    double seconds = (double)g->fixture.duration / HNS;
    UINT64 expected_frames = (UINT64)(seconds * 60);
    UINT64 expected_pcm = (UINT64)(seconds * g->fixture.rate * g->fixture.channels);
    LONGLONG overlap = overlap_time(v, a);
    LONGLONG start_delta, end_delta, minimum = g->fixture.duration * 9 / 10;
    LONGLONG maximum = g->fixture.duration + 2 * HNS;
    int ok = 1;
#define REQUIRE(condition, message) do { \
    if (!(condition)) { fprintf(stderr, "FAIL criterion %s\n", message); ok = 0; } \
} while (0)
    REQUIRE(v->stream.have && a->stream.have, "both branches delivered samples");
    if (!v->stream.have || !a->stream.have) return 0;
    start_delta = v->stream.first > a->stream.first ?
                  v->stream.first - a->stream.first : a->stream.first - v->stream.first;
    end_delta = v->stream.end > a->stream.end ?
                v->stream.end - a->stream.end : a->stream.end - v->stream.end;
    REQUIRE(v->stream.bad == 0 && a->stream.bad == 0, "valid samples and durations");
    REQUIRE(v->stream.regressions == 0 && a->stream.regressions == 0,
            "monotonic timestamps");
    REQUIRE(v->stream.end - v->stream.first >= minimum &&
            v->stream.end - v->stream.first <= maximum, "near-full video duration");
    REQUIRE(a->stream.end - a->stream.first >= minimum &&
            a->stream.end - a->stream.first <= maximum, "near-full audio duration");
    REQUIRE(overlap >= minimum && overlap <= maximum, "near-full A/V overlap");
    REQUIRE(start_delta <= 2 * HNS && end_delta <= 2 * HNS, "A/V alignment");
    REQUIRE(v->stream.count >= expected_frames / 2 &&
            v->stream.count <= expected_frames * 2, "plausible 60 fps frame count");
    REQUIRE(a->stream.count >= expected_pcm * 9 / 10 &&
            a->stream.count <= expected_pcm * 11 / 10, "plausible PCM sample count");
    REQUIRE(v->nonblack >= 30 && v->nonblack * 20 >= v->stream.count,
            "nonblack video throughout the clip");
    REQUIRE(v->changed >= 20 && v->changed * 4 >= v->nonblack,
            "changing nonblack video");
    REQUIRE(a->nonzero * 4 >= a->stream.count, "nonzero PCM throughout the clip");
    REQUIRE(a->audible * 10 >= a->stream.count, "audible PCM throughout the clip");
    REQUIRE(a->peak >= 500 && a->stream.count && a->squares / a->stream.count >= 400.0,
            "audible PCM peak and RMS");
#undef REQUIRE
    if (!ok) print_stats("FAIL stats", v, a);
    return ok;
}

static HRESULT play_to_eos(IMFMediaSession *session, Grabber *g,
                           VideoStats *final_video, AudioStats *final_audio, int *ended)
{
    ULONGLONG deadline = GetTickCount64() + PLAY_TIMEOUT_MS;
    ULONGLONG last_progress = GetTickCount64();
    UINT64 last_frames = 0, last_pcm = 0;
    for (;;)
    {
        VideoStats v;
        AudioStats a;
        IMFMediaEvent *event = NULL;
        MediaEventType type;
        ULONGLONG now = GetTickCount64();
        HRESULT hr;
        grabber_snapshot(g, &v, &a);
        if (v.stream.count != last_frames || a.stream.count != last_pcm)
        {
            last_frames = v.stream.count;
            last_pcm = a.stream.count;
            last_progress = now;
        }
        if (v.stream.bad || a.stream.bad || v.stream.regressions || a.stream.regressions)
        {
            print_stats("FAIL stream", &v, &a);
            return MF_E_INVALIDMEDIATYPE;
        }
        if (now - last_progress > 15000 || now >= deadline)
        {
            print_stats("FAIL playback timeout", &v, &a);
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        hr = IMFMediaSession_GetEvent(session, MF_EVENT_FLAG_NO_WAIT, &event);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) { Sleep(20); continue; }
        if (FAILED(hr)) { print_hr("playback GetEvent", hr); return hr; }
        hr = IMFMediaEvent_GetType(event, &type);
        if (FAILED(hr)) { RELEASE(event); return hr; }
        if (type == MESessionEnded)
        {
            hr = event_status(event);
            RELEASE(event);
            if (FAILED(hr)) { print_hr("MESessionEnded status", hr); return hr; }
            *ended = 1;
            Sleep(100);
            grabber_snapshot(g, final_video, final_audio);
            return validate_whole_clip(g, final_video, final_audio) ? S_OK : E_FAIL;
        }
        if (type == MEError || type == MESessionClosed)
        {
            hr = event_status(event);
            fprintf(stderr, "FAIL playback event %d status=0x%08lx\n",
                    (int)type, (unsigned long)hr);
            RELEASE(event);
            return FAILED(hr) ? hr : MF_E_UNEXPECTED;
        }
        RELEASE(event);
    }
}

static HRESULT get_pair(IMFMediaType *type, REFGUID key, UINT32 *a, UINT32 *b)
{
    UINT64 value;
    HRESULT hr = IMFMediaType_GetUINT64(type, key, &value);
    if (SUCCEEDED(hr)) { *a = (UINT32)(value >> 32); *b = (UINT32)value; }
    return hr;
}

static HRESULT set_pair(IMFMediaType *type, REFGUID key, UINT32 a, UINT32 b)
{
    return IMFMediaType_SetUINT64(type, key, ((UINT64)a << 32) | b);
}

static HRESULT select_streams(IMFPresentationDescriptor *pd,
                              IMFStreamDescriptor **audio_sd, IMFMediaType **audio_type,
                              IMFStreamDescriptor **video_sd, IMFMediaType **video_type)
{
    DWORD count, i;
    HRESULT hr = IMFPresentationDescriptor_GetStreamDescriptorCount(pd, &count);
    if (FAILED(hr)) return hr;
    for (i = 0; i < count; i++)
    {
        IMFStreamDescriptor *sd = NULL;
        IMFMediaTypeHandler *handler = NULL;
        IMFMediaType *type = NULL;
        GUID major;
        BOOL selected;
        int audio, video;
        hr = IMFPresentationDescriptor_GetStreamDescriptorByIndex(pd, i, &selected, &sd);
        if (SUCCEEDED(hr)) hr = IMFStreamDescriptor_GetMediaTypeHandler(sd, &handler);
        if (SUCCEEDED(hr)) hr = IMFMediaTypeHandler_GetMajorType(handler, &major);
        if (FAILED(hr)) goto next;
        audio = IsEqualGUID(&major, &MFMediaType_Audio);
        video = IsEqualGUID(&major, &MFMediaType_Video);
        if (!audio && !video)
        {
            hr = IMFPresentationDescriptor_DeselectStream(pd, i);
            goto next;
        }
        if ((audio && *audio_sd) || (video && *video_sd)) { hr = MF_E_INVALIDMEDIATYPE; goto next; }
        hr = IMFMediaTypeHandler_GetCurrentMediaType(handler, &type);
        if (FAILED(hr)) goto next;
        if (audio) { *audio_sd = sd; *audio_type = type; }
        else { *video_sd = sd; *video_type = type; }
        sd = NULL;
        type = NULL;
        hr = IMFPresentationDescriptor_SelectStream(pd, i);
next:
        RELEASE(type); RELEASE(handler); RELEASE(sd);
        if (FAILED(hr)) return hr;
    }
    return *audio_sd && *video_sd ? S_OK : MF_E_NOT_FOUND;
}

static HRESULT make_output(int video, const Fixture *f, IMFMediaType **out)
{
    IMFMediaType *type = NULL;
    HRESULT hr = MFCreateMediaType(&type);
    if (FAILED(hr)) return hr;
    if (video)
    {
        CHECK(IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video));
        CHECK(IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFVideoFormat_NV12));
        CHECK(set_pair(type, &MF_MT_FRAME_SIZE, f->width, f->height));
        CHECK(set_pair(type, &MF_MT_FRAME_RATE, f->frame_num, f->frame_den));
        CHECK(set_pair(type, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_DEFAULT_STRIDE, f->width));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_SAMPLE_SIZE, f->width * f->height * 3 / 2));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_FIXED_SIZE_SAMPLES, TRUE));
    }
    else
    {
        UINT32 align = f->channels * 2;
        CHECK(IMFMediaType_SetGUID(type, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio));
        CHECK(IMFMediaType_SetGUID(type, &MF_MT_SUBTYPE, &MFAudioFormat_PCM));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_AUDIO_NUM_CHANNELS, f->channels));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_AUDIO_SAMPLES_PER_SECOND, f->rate));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_AUDIO_VALID_BITS_PER_SAMPLE, 16));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_AUDIO_BLOCK_ALIGNMENT, align));
        CHECK(IMFMediaType_SetUINT32(type, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, f->rate * align));
    }
    CHECK(IMFMediaType_SetUINT32(type, &MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
    *out = type;
    type = NULL;
cleanup:
    RELEASE(type);
    return hr;
}

static HRESULT create_sink(IMFMediaType *type, Grabber *g, IMFActivate **activate,
                           IMFMediaSink **sink, IMFStreamSink **stream)
{
    HRESULT hr;
    CHECK(MFCreateSampleGrabberSinkActivate(type, &g->iface, activate));
    CHECK(IMFActivate_ActivateObject(*activate, &IID_IMFMediaSink, (void **)sink));
    CHECK(IMFMediaSink_GetStreamSinkByIndex(*sink, 0, stream));
cleanup:
    return hr;
}

static HRESULT add_branch(IMFTopology *topology, IMFMediaSource *source,
                          IMFPresentationDescriptor *pd, IMFStreamDescriptor *sd,
                          IMFStreamSink *stream)
{
    IMFTopologyNode *source_node = NULL, *output_node = NULL;
    HRESULT hr;
    CHECK(MFCreateTopologyNode(MF_TOPOLOGY_SOURCESTREAM_NODE, &source_node));
    CHECK(MFCreateTopologyNode(MF_TOPOLOGY_OUTPUT_NODE, &output_node));
    CHECK(IMFTopologyNode_SetUnknown(source_node, &MF_TOPONODE_SOURCE, (IUnknown *)source));
    CHECK(IMFTopologyNode_SetUnknown(source_node, &MF_TOPONODE_PRESENTATION_DESCRIPTOR,
                                     (IUnknown *)pd));
    CHECK(IMFTopologyNode_SetUnknown(source_node, &MF_TOPONODE_STREAM_DESCRIPTOR, (IUnknown *)sd));
    CHECK(IMFTopologyNode_SetObject(output_node, (IUnknown *)stream));
    CHECK(IMFTopology_AddNode(topology, source_node));
    CHECK(IMFTopology_AddNode(topology, output_node));
    CHECK(IMFTopologyNode_ConnectOutput(source_node, 0, output_node, 0));
cleanup:
    RELEASE(output_node); RELEASE(source_node);
    return hr;
}

static WCHAR *path_to_url(const WCHAR *path)
{
    size_t length = wcslen(path), i, prefix;
    const WCHAR *start = path[0] == L'\\' && path[1] == L'\\' ? L"file:" : L"file://";
    WCHAR *url;
    prefix = wcslen(start);
    url = malloc((prefix + length + 1) * sizeof(*url));
    if (!url) return NULL;
    memcpy(url, start, prefix * sizeof(*url));
    for (i = 0; i < length; i++) url[prefix + i] = path[i] == L'\\' ? L'/' : path[i];
    url[prefix + length] = L'\0';
    return url;
}

static int absolute_path(const WCHAR *path)
{
    return (path[0] == L'\\' && path[1] == L'\\') ||
           (iswalpha(path[0]) && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'));
}

static HRESULT run_test(const WCHAR *path)
{
    IMFMediaSession *session = NULL;
    IMFSourceResolver *resolver = NULL;
    IUnknown *object = NULL;
    IMFMediaSource *source = NULL;
    IMFPresentationDescriptor *pd = NULL;
    IMFStreamDescriptor *audio_sd = NULL, *video_sd = NULL;
    IMFMediaType *audio_input = NULL, *video_input = NULL, *audio_output = NULL, *video_output = NULL;
    IMFActivate *audio_activate = NULL, *video_activate = NULL;
    IMFMediaSink *audio_sink = NULL, *video_sink = NULL;
    IMFStreamSink *audio_stream = NULL, *video_stream = NULL;
    IMFTopology *topology = NULL;
    Grabber *grabber = NULL;
    WCHAR *url = NULL;
    MF_OBJECT_TYPE object_type;
    Fixture fixture;
    VideoStats final_video;
    AudioStats final_audio;
    GUID subtype;
    PROPVARIANT position;
    int started = 0, ended = 0, mf_started = 0;
    HRESULT hr;
    memset(&fixture, 0, sizeof(fixture));
    memset(&final_video, 0, sizeof(final_video));
    memset(&final_audio, 0, sizeof(final_audio));
    hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) { print_hr("MFStartup", hr); return hr; }
    mf_started = 1;
    CHECK(MFCreateMediaSession(NULL, &session));
    CHECK(MFCreateSourceResolver(&resolver));
    url = path_to_url(path);
    if (!url) { hr = E_OUTOFMEMORY; goto cleanup; }
    CHECK(IMFSourceResolver_CreateObjectFromURL(resolver, url, MF_RESOLUTION_MEDIASOURCE,
                                                 NULL, &object_type, &object));
    if (object_type != MF_OBJECT_MEDIASOURCE) { hr = MF_E_INVALIDMEDIATYPE; goto cleanup; }
    CHECK(IUnknown_QueryInterface(object, &IID_IMFMediaSource, (void **)&source));
    CHECK(IMFMediaSource_CreatePresentationDescriptor(source, &pd));
    CHECK(IMFPresentationDescriptor_GetUINT64(pd, &MF_PD_DURATION, &fixture.duration));
    if (fixture.duration < 20 * HNS || fixture.duration > 40 * HNS)
    {
        fprintf(stderr, "FAIL fixture duration %.3f seconds\n", (double)fixture.duration / HNS);
        hr = MF_E_INVALIDMEDIATYPE;
        goto cleanup;
    }
    CHECK(select_streams(pd, &audio_sd, &audio_input, &video_sd, &video_input));
    CHECK(IMFMediaType_GetGUID(video_input, &MF_MT_SUBTYPE, &subtype));
    if (!IsEqualGUID(&subtype, &MFVideoFormat_H264)) { hr = MF_E_INVALIDMEDIATYPE; goto cleanup; }
    CHECK(get_pair(video_input, &MF_MT_FRAME_SIZE, &fixture.width, &fixture.height));
    CHECK(get_pair(video_input, &MF_MT_FRAME_RATE, &fixture.frame_num, &fixture.frame_den));
    if (fixture.width != 1920 || fixture.height != 1080 || !fixture.frame_den ||
        !((fixture.frame_num == 60 * fixture.frame_den) ||
          (fixture.frame_num == 60000 && fixture.frame_den == 1001)))
    {
        print_hr("expected H264 1080p60", MF_E_INVALIDMEDIATYPE);
        hr = MF_E_INVALIDMEDIATYPE;
        goto cleanup;
    }
    CHECK(IMFMediaType_GetGUID(audio_input, &MF_MT_SUBTYPE, &subtype));
    if (!IsEqualGUID(&subtype, &MFAudioFormat_AAC)) { hr = MF_E_INVALIDMEDIATYPE; goto cleanup; }
    CHECK(IMFMediaType_GetUINT32(audio_input, &MF_MT_AUDIO_NUM_CHANNELS, &fixture.channels));
    CHECK(IMFMediaType_GetUINT32(audio_input, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &fixture.rate));
    if (!fixture.channels || fixture.channels > 8 || fixture.rate < 8000 || fixture.rate > 192000)
    {
        hr = MF_E_INVALIDMEDIATYPE;
        goto cleanup;
    }
    CHECK(grabber_new(&fixture, &grabber));
    CHECK(make_output(1, &fixture, &video_output));
    CHECK(make_output(0, &fixture, &audio_output));
    CHECK(create_sink(audio_output, grabber, &audio_activate, &audio_sink, &audio_stream));
    CHECK(create_sink(video_output, grabber, &video_activate, &video_sink, &video_stream));
    CHECK(MFCreateTopology(&topology));
    CHECK(add_branch(topology, source, pd, audio_sd, audio_stream));
    CHECK(add_branch(topology, source, pd, video_sd, video_stream));
    CHECK(IMFMediaSession_SetTopology(session, MFSESSION_SETTOPOLOGY_IMMEDIATE, topology));
    CHECK(wait_event(session, MESessionTopologySet, 20000));
    memset(&position, 0, sizeof(position));
    position.vt = VT_I8;
    CHECK(IMFMediaSession_Start(session, &GUID_NULL, &position));
    CHECK(wait_event(session, MESessionStarted, 10000));
    started = 1;
    CHECK(play_to_eos(session, grabber, &final_video, &final_audio, &ended));

cleanup:
    grabber_stop(grabber);
    if (session)
    {
        HRESULT close_hr;
        if (started && !ended) IMFMediaSession_Stop(session);
        close_hr = IMFMediaSession_Close(session);
        if (SUCCEEDED(hr) && SUCCEEDED(close_hr)) close_hr = wait_event(session, MESessionClosed, 5000);
        if (SUCCEEDED(hr) && FAILED(close_hr)) { print_hr("session close", close_hr); hr = close_hr; }
        close_hr = IMFMediaSession_Shutdown(session);
        if (SUCCEEDED(hr) && FAILED(close_hr)) { print_hr("session shutdown", close_hr); hr = close_hr; }
    }
    if (source)
    {
        HRESULT source_hr = IMFMediaSource_Shutdown(source);
        if (SUCCEEDED(hr) && FAILED(source_hr)) { print_hr("source shutdown", source_hr); hr = source_hr; }
    }
    if (video_sink) IMFMediaSink_Shutdown(video_sink);
    if (audio_sink) IMFMediaSink_Shutdown(audio_sink);
    if (video_activate) IMFActivate_ShutdownObject(video_activate);
    if (audio_activate) IMFActivate_ShutdownObject(audio_activate);
    RELEASE(topology); RELEASE(video_stream); RELEASE(audio_stream);
    RELEASE(video_sink); RELEASE(audio_sink); RELEASE(video_activate); RELEASE(audio_activate);
    RELEASE(video_output); RELEASE(audio_output); RELEASE(video_input); RELEASE(audio_input);
    RELEASE(video_sd); RELEASE(audio_sd); RELEASE(pd); RELEASE(source); RELEASE(object);
    RELEASE(resolver); RELEASE(session);
    if (grabber) IMFSampleGrabberSinkCallback_Release(&grabber->iface);
    free(url);
    if (mf_started)
    {
        HRESULT shutdown_hr = MFShutdown();
        if (SUCCEEDED(hr) && FAILED(shutdown_hr)) { print_hr("MFShutdown", shutdown_hr); hr = shutdown_hr; }
    }
    if (FAILED(hr)) return hr;
    printf("PASS frames=%llu nonblack=%llu changed=%llu pcm=%llu nonzero=%llu "
           "audible=%llu peak=%d overlap_ms=%lld duration_ms=%llu\n",
           (unsigned long long)final_video.stream.count,
           (unsigned long long)final_video.nonblack,
           (unsigned long long)final_video.changed,
           (unsigned long long)final_audio.stream.count,
           (unsigned long long)final_audio.nonzero,
           (unsigned long long)final_audio.audible, final_audio.peak,
           (long long)(overlap_time(&final_video, &final_audio) / 10000),
           (unsigned long long)(fixture.duration / 10000));
    return S_OK;
}

int main(int argc, char **argv)
{
    HRESULT hr;
    (void)argv;
    if (argc != 2)
    {
        fprintf(stderr, "usage: mf-cutscene.exe X:\\absolute\\fixture.mp4\n");
        return 2;
    }
    if (!absolute_path(__wargv[1]))
    {
        fprintf(stderr, "FAIL expected an absolute Windows path\n");
        return 2;
    }
    hr = run_test(__wargv[1]);
    return SUCCEEDED(hr) ? 0 : 1;
}
