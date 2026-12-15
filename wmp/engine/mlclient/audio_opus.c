/*
 * audio_opus.c - Moonlight Common C audio renderer backed by ESPlusPlayer.
 * Opus is initially submitted compressed; a Tizen decoder rejection switches
 * the stream to FFmpeg decoding and PCM_S16LE. Dolby remains passthrough.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include "opus_multistream.h"
#include "opus_eac3_transcoder.h"
#include "dolby_pcm_decoder.h"
#include "engine_pulseaudio.h"
#include "mlengine.h"
#include "surround_upmix_notification.h"

#include "Limelight.h"
#include "esplus_player.h"
#include "esplus_stats.h"
#include "mltrace.h"
#include "mldiag.h"


#define ALOG(...) fprintf(stderr, "[audio] " __VA_ARGS__)
#define DOLBY_SAMPLE_RATE 48000u

static int s_sample_rate = 48000;
static int s_channel_count;
static int s_requested_channel_count;
static int s_samples_per_frame = 240;
static unsigned char s_opus_head[21 + AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT];
static uint32_t s_opus_head_size;
static int s_dolby;
static int s_dolby_passthrough_enabled;
static wmp_esplus_audio_mime_e s_dolby_mime;
static int s_opus_fallback_available;
static int s_opus_fallback_ffmpeg_active; /* FFmpeg is used only if ESPlus rejects compressed Opus. */
static int s_opus_ffmpeg_active; /* Process in Moonlight: FFmpeg Opus -> PCM. */
static int s_opus_fallback_failed;
static int s_opus_eac3_transcoding;
static int s_opus_eac3_failed;
static int s_dolby_software_active;
static int s_pulseaudio_active;
static int s_pulseaudio_failed;
static int s_surround_upmix_enabled; /* Last state confirmed by the audio processing route. */
static int s_surround_upmix_requested;
static int s_surround_upmix_previous_enabled;
static uint64_t s_surround_upmix_request_id;
static int s_audio_playback_mode = ML_ENGINE_AUDIO_PLAYBACK_DIRECT;

static pthread_mutex_t s_audio_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_audio_lifecycle_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t s_audio_metadata_drain_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_audio_metadata_drain_cond = PTHREAD_COND_INITIALIZER;
static int s_audio_accepting;
static int s_audio_rebuilding;
static int s_audio_closing;
static int s_audio_catchup_paused;
static int s_audio_catchup_was_accepting;
static unsigned s_audio_active_producers;
static unsigned s_audio_rebuild_target_generation;
/* Bridges ar_decodePlay() to the immediately following metadata callback.
 * Use a POSIX thread-specific key rather than ELF thread-local storage:
 * libmlengine.so is loaded by ManualLoader, which does not support ELF TLS. */
static pthread_key_t s_audio_metadata_callback_key;
static pthread_once_t s_audio_metadata_callback_key_once = PTHREAD_ONCE_INIT;
static int s_audio_metadata_callback_key_status = -1;
static volatile uint64_t s_audio_metadata_callbacks_pending;
typedef void (*audio_sample_metadata_observer_t)(
    char *data, int len, const AUDIO_SAMPLE_METADATA *metadata);
static audio_sample_metadata_observer_t s_audio_metadata_observer;

void AudEsplus_SetAudioMetadataObserver(audio_sample_metadata_observer_t observer)
{
    __atomic_store_n(&s_audio_metadata_observer, observer, __ATOMIC_RELEASE);
}

static void audio_metadata_callback_key_create(void)
{
    s_audio_metadata_callback_key_status =
        pthread_key_create(&s_audio_metadata_callback_key, NULL);
}

static int audio_metadata_callback_pending_set(int pending)
{
    if (pthread_once(&s_audio_metadata_callback_key_once,
                     audio_metadata_callback_key_create) != 0 ||
        s_audio_metadata_callback_key_status != 0)
        return 0;

    return pthread_setspecific(s_audio_metadata_callback_key,
                               pending ? (void *)1 : NULL) == 0;
}

static int audio_metadata_callback_pending_get(void)
{
    if (pthread_once(&s_audio_metadata_callback_key_once,
                     audio_metadata_callback_key_create) != 0 ||
        s_audio_metadata_callback_key_status != 0)
        return 0;

    return pthread_getspecific(s_audio_metadata_callback_key) != NULL;
}

/* The producer count is finalized before a drain waiter starts. The metadata
 * callback changes it while holding this dedicated mutex, preventing a lost
 * wake between the waiter's count check and pthread_cond_wait(). */
static void audio_metadata_callbacks_wait_drained(void)
{
    pthread_mutex_lock(&s_audio_metadata_drain_lock);
    while (__atomic_load_n(&s_audio_metadata_callbacks_pending, __ATOMIC_ACQUIRE) != 0)
        pthread_cond_wait(&s_audio_metadata_drain_cond, &s_audio_metadata_drain_lock);
    pthread_mutex_unlock(&s_audio_metadata_drain_lock);
}


/*
 * ESPlus can reject an audio packet transiently while its feeder is not ready
 * or its input queue is full. Keep a bounded FIFO of owned packet copies and
 * retry it in order before submitting newer audio. The FIFO is drained by
 * subsequent audio callbacks; it never blocks the transport callback waiting
 * for ESPlus capacity.
 */
#define AUDIO_PENDING_MAX_DURATION_NS 100000000ull
#define AUDIO_PENDING_RETRY_BUDGET 16u

typedef struct audio_pending_packet {
    wmp_esplus_packet_t packet;
    uint8_t *payload;
    uint32_t codec;
    struct audio_pending_packet *next;
} audio_pending_packet_t;

static pthread_mutex_t s_audio_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static audio_pending_packet_t *s_audio_pending_head;
static audio_pending_packet_t *s_audio_pending_tail;
static unsigned s_audio_pending_count;
static size_t s_audio_pending_bytes;
static uint64_t s_audio_pending_duration_ns;
static uint64_t s_audio_pending_rebase_pts_ns;
static int s_audio_pending_pts_initialized;
static int s_audio_pending_pts_rebase_to_clock;

static uint64_t opus_monotonic_ns(void);

typedef struct {
    uint64_t session_start_ns;
    uint64_t first_input_ns;
    uint64_t last_report_ns;
    uint64_t input_packets;
    uint64_t input_bytes;
    uint64_t submit_attempts;
    uint64_t submit_successes;
    uint64_t submit_not_prepared;
    uint64_t submit_backpressure;
    uint64_t submit_other_failures;
    uint64_t retry_attempts;
    uint64_t retry_successes;
    uint64_t retry_not_prepared;
    uint64_t retry_backpressure;
    uint64_t queue_enqueued;
    uint64_t queue_dropped;
    uint64_t queue_cleared;
    uint64_t audio_sync_policy_rejected;
    uint64_t first_success_ms;
    unsigned max_queue_packets;
    size_t max_queue_bytes;
    uint64_t max_queue_duration_ns;
    int first_success_seen;
    int last_status;
    int last_raw_status;
} audio_fifo_diagnostics_t;

static audio_fifo_diagnostics_t s_audio_fifo_diag;

/* Virtual 1x input-admission model; not ESPlus playback depth. */
#define AUDIO_SYNC_MARGIN_NS 100000000ull
typedef struct {
    int policy_enabled;
    int diagnostics_enabled;
    uint64_t first_input_ns;
    uint64_t last_report_ns;
    uint64_t estimated_end_ns;
    uint64_t packets;
    uint64_t hypothetical_accepted;
    uint64_t hypothetical_drops;
    uint64_t policy_accepted;
    uint64_t policy_dropped;
    uint64_t max_ahead_ns;
} audio_sync_diagnostics_t;

typedef struct {
    uint64_t elapsed_ms;
    uint64_t estimated_end_ms;
    uint64_t ahead_ms;
    uint64_t packets;
    uint64_t hypothetical_accepted;
    uint64_t hypothetical_drops;
    uint64_t policy_accepted;
    uint64_t policy_dropped;
    uint64_t max_ahead_ms;
} audio_sync_diagnostic_snapshot_t;

static audio_sync_diagnostics_t s_audio_sync_diag;
static int audio_sync_update_locked(
    uint64_t duration_ns, uint64_t now_ns,
    audio_sync_diagnostic_snapshot_t *snapshot, int *report);

static volatile int s_audio_codec_candidate;
static volatile int s_audio_codec_active;

static void audio_diag_reset_session(void)
{
    pthread_mutex_lock(&s_audio_pending_lock);
    memset(&s_audio_fifo_diag, 0, sizeof(s_audio_fifo_diag));
    s_audio_fifo_diag.session_start_ns = opus_monotonic_ns();
    s_audio_fifo_diag.last_status = -1;
    s_audio_fifo_diag.last_raw_status = -1;
    pthread_mutex_unlock(&s_audio_pending_lock);
}

static void audio_diag_record_input(uint32_t bytes)
{
    pthread_mutex_lock(&s_audio_pending_lock);
    if (s_audio_fifo_diag.first_input_ns == 0)
        s_audio_fifo_diag.first_input_ns = opus_monotonic_ns();
    ++s_audio_fifo_diag.input_packets;
    s_audio_fifo_diag.input_bytes += bytes;
    pthread_mutex_unlock(&s_audio_pending_lock);
}

/* Called with s_audio_pending_lock held, immediately after each ESPlus submit. */
static void audio_diag_record_submit_locked(wmp_esplus_submit_result_t result,
                                            int queued_retry)
{
    ++s_audio_fifo_diag.submit_attempts;
    if (queued_retry)
        ++s_audio_fifo_diag.retry_attempts;
    s_audio_fifo_diag.last_status = (int)result.status;
    s_audio_fifo_diag.last_raw_status = result.raw_status;
    switch (result.status) {
    case WMP_ESPLUS_SUBMIT_SUCCESS:
        ++s_audio_fifo_diag.submit_successes;
        if (queued_retry)
            ++s_audio_fifo_diag.retry_successes;
        if (!s_audio_fifo_diag.first_success_seen) {
            uint64_t now_ns = opus_monotonic_ns();
            uint64_t first_ns = s_audio_fifo_diag.first_input_ns;
            s_audio_fifo_diag.first_success_seen = 1;
            s_audio_fifo_diag.first_success_ms =
                first_ns && now_ns >= first_ns ? (now_ns - first_ns) / 1000000ull : 0;
        }
        break;
    case WMP_ESPLUS_SUBMIT_NOT_PREPARED:
        ++s_audio_fifo_diag.submit_not_prepared;
        if (queued_retry)
            ++s_audio_fifo_diag.retry_not_prepared;
        break;
    case WMP_ESPLUS_SUBMIT_BACKPRESSURE:
        ++s_audio_fifo_diag.submit_backpressure;
        if (queued_retry)
            ++s_audio_fifo_diag.retry_backpressure;
        break;
    default:
        ++s_audio_fifo_diag.submit_other_failures;
        break;
    }
}

static void audio_diag_report(int force)
{
    audio_fifo_diagnostics_t snapshot;
    uint64_t now_ns = opus_monotonic_ns();
    uint64_t session_ms;
    unsigned queued_packets;
    size_t queued_bytes;
    uint64_t queued_duration_ns;
    long long first_success_ms;
    long long first_input_ms;

    pthread_mutex_lock(&s_audio_pending_lock);
    if (s_audio_fifo_diag.session_start_ns == 0 ||
        (!force && s_audio_fifo_diag.last_report_ns != 0 &&
         now_ns - s_audio_fifo_diag.last_report_ns < 1000000000ull)) {
        pthread_mutex_unlock(&s_audio_pending_lock);
        return;
    }
    s_audio_fifo_diag.last_report_ns = now_ns;
    snapshot = s_audio_fifo_diag;
    queued_packets = s_audio_pending_count;
    queued_bytes = s_audio_pending_bytes;
    queued_duration_ns = s_audio_pending_duration_ns;
    first_success_ms = snapshot.first_success_seen
        ? (long long)snapshot.first_success_ms : -1ll;
    first_input_ms = snapshot.first_input_ns >= snapshot.session_start_ns &&
        snapshot.first_input_ns != 0
        ? (long long)((snapshot.first_input_ns - snapshot.session_start_ns) / 1000000ull)
        : -1ll;
    pthread_mutex_unlock(&s_audio_pending_lock);

    session_ms = now_ns >= snapshot.session_start_ns
        ? (now_ns - snapshot.session_start_ns) / 1000000ull : 0;
    /* MLT_DIAG compiles out in native unit-test builds without MLT_TRACE. */
    (void)session_ms;
    (void)queued_packets;
    (void)queued_bytes;
    (void)queued_duration_ns;
    (void)first_success_ms;
    (void)first_input_ms;
    MLT_DIAG("audio_fifo flow session_ms=%llu input_packets=%llu input_bytes=%llu submit_attempts=%llu success=%llu not_prepared=%llu backpressure=%llu other_failures=%llu retry_attempts=%llu retry_success=%llu retry_not_prepared=%llu retry_backpressure=%llu",
        (unsigned long long)session_ms,
        (unsigned long long)snapshot.input_packets,
        (unsigned long long)snapshot.input_bytes,
        (unsigned long long)snapshot.submit_attempts,
        (unsigned long long)snapshot.submit_successes,
        (unsigned long long)snapshot.submit_not_prepared,
        (unsigned long long)snapshot.submit_backpressure,
        (unsigned long long)snapshot.submit_other_failures,
        (unsigned long long)snapshot.retry_attempts,
        (unsigned long long)snapshot.retry_successes,
        (unsigned long long)snapshot.retry_not_prepared,
        (unsigned long long)snapshot.retry_backpressure);
    MLT_DIAG("audio_fifo queue pending_packets=%u pending_bytes=%zu pending_duration_ms=%llu duration_limit_ms=%llu retry_budget=%u peak_packets=%u peak_bytes=%zu peak_duration_ms=%llu enqueued=%llu dropped=%llu cleared=%llu audio_sync_policy_rejected=%llu first_input_ms=%lld first_success_ms=%lld last_status=%d last_raw=%d codec_candidate=%d codec_active=%d",
        queued_packets, queued_bytes,
        (unsigned long long)(queued_duration_ns / 1000000ull),
        (unsigned long long)(AUDIO_PENDING_MAX_DURATION_NS / 1000000ull),
        AUDIO_PENDING_RETRY_BUDGET,
        snapshot.max_queue_packets, snapshot.max_queue_bytes,
        (unsigned long long)(snapshot.max_queue_duration_ns / 1000000ull),
        (unsigned long long)snapshot.queue_enqueued,
        (unsigned long long)snapshot.queue_dropped,
        (unsigned long long)snapshot.queue_cleared,
        (unsigned long long)snapshot.audio_sync_policy_rejected,
        first_input_ms, first_success_ms,
        snapshot.last_status, snapshot.last_raw_status,
        __atomic_load_n(&s_audio_codec_candidate, __ATOMIC_ACQUIRE),
        __atomic_load_n(&s_audio_codec_active, __ATOMIC_ACQUIRE));

}

static void audio_pending_clear(const char *reason, int rebase_to_clock)
{
    audio_pending_packet_t *entry;
    unsigned cleared_packets;
    size_t cleared_bytes;
    pthread_mutex_lock(&s_audio_pending_lock);
    cleared_packets = s_audio_pending_count;
    cleared_bytes = s_audio_pending_bytes;
    s_audio_fifo_diag.queue_cleared += cleared_packets;
    while ((entry = s_audio_pending_head) != NULL) {
        s_audio_pending_head = entry->next;
        free(entry->payload);
        free(entry);
    }
    s_audio_pending_tail = NULL;
    s_audio_pending_count = 0;
    s_audio_pending_bytes = 0;
    s_audio_pending_duration_ns = 0;
    s_audio_pending_rebase_pts_ns = 0;
    s_audio_pending_pts_initialized = 0;
    s_audio_pending_pts_rebase_to_clock = rebase_to_clock;
    pthread_mutex_unlock(&s_audio_pending_lock);
    /* reason and cleared_bytes are consumed only by the optional trace macro. */
    (void)reason;
    (void)cleared_bytes;
    if (cleared_packets != 0)
        MLT_DIAG("audio_fifo clear reason=%s packets=%u bytes=%zu",
                 reason ? reason : "unspecified", cleared_packets, cleared_bytes);
}

static int audio_pending_enqueue_locked(const wmp_esplus_packet_t *packet,
                                        uint32_t codec)
{
    audio_pending_packet_t *entry;
    if (!packet || !packet->data || packet->size == 0 ||
        packet->duration_ns == 0 ||
        packet->duration_ns > AUDIO_PENDING_MAX_DURATION_NS ||
        s_audio_pending_duration_ns > AUDIO_PENDING_MAX_DURATION_NS ||
        packet->duration_ns >
            AUDIO_PENDING_MAX_DURATION_NS - s_audio_pending_duration_ns) {
        ++s_audio_fifo_diag.queue_dropped;
        ALOG("audio retry queue duration limit/invalid packet; dropping newest packet (queued_ms=%llu packet_ms=%llu limit_ms=%llu)\n",
             (unsigned long long)(s_audio_pending_duration_ns / 1000000ull),
             (unsigned long long)(packet ? packet->duration_ns / 1000000ull : 0),
             (unsigned long long)(AUDIO_PENDING_MAX_DURATION_NS / 1000000ull));
        return -1;
    }
    entry = calloc(1, sizeof(*entry));
    if (!entry) {
        ++s_audio_fifo_diag.queue_dropped;
        ALOG("audio retry queue allocation failed; dropping packet\n");
        return -1;
    }
    entry->payload = malloc(packet->size);
    if (!entry->payload) {
        free(entry);
        ++s_audio_fifo_diag.queue_dropped;
        ALOG("audio retry queue payload allocation failed; dropping packet\n");
        return -1;
    }
    memcpy(entry->payload, packet->data, packet->size);
    entry->packet = *packet;
    entry->packet.data = entry->payload;
    entry->codec = codec;
    if (s_audio_pending_tail)
        s_audio_pending_tail->next = entry;
    else
        s_audio_pending_head = entry;
    s_audio_pending_tail = entry;
    ++s_audio_pending_count;
    s_audio_pending_bytes += packet->size;
    s_audio_pending_duration_ns += packet->duration_ns;
    ++s_audio_fifo_diag.queue_enqueued;

    if (s_audio_pending_count > s_audio_fifo_diag.max_queue_packets)
        s_audio_fifo_diag.max_queue_packets = s_audio_pending_count;
    if (s_audio_pending_bytes > s_audio_fifo_diag.max_queue_bytes)
        s_audio_fifo_diag.max_queue_bytes = s_audio_pending_bytes;
    if (s_audio_pending_duration_ns > s_audio_fifo_diag.max_queue_duration_ns)
        s_audio_fifo_diag.max_queue_duration_ns = s_audio_pending_duration_ns;
    return 0;
}

static void audio_pending_pop_locked(void)
{
    audio_pending_packet_t *entry = s_audio_pending_head;
    if (!entry) return;
    s_audio_pending_head = entry->next;
    if (!s_audio_pending_head) s_audio_pending_tail = NULL;
    --s_audio_pending_count;
    s_audio_pending_bytes -= entry->packet.size;
    s_audio_pending_duration_ns -= entry->packet.duration_ns;
    free(entry->payload);
    free(entry);
}

static void audio_pending_mark_submitted(const wmp_esplus_packet_t *packet,
                                         uint32_t codec)
{
    uint64_t next_pts;
    __atomic_store_n(&s_audio_codec_active, (int)codec, __ATOMIC_RELEASE);
    if (!packet || packet->duration_ns == 0) return;
    next_pts = UINT64_MAX - packet->pts_ns < packet->duration_ns
        ? UINT64_MAX : packet->pts_ns + packet->duration_ns;
    if (!s_audio_pending_pts_initialized ||
        next_pts > s_audio_pending_rebase_pts_ns)
        s_audio_pending_rebase_pts_ns = next_pts;
    s_audio_pending_pts_initialized = 1;
    s_audio_pending_pts_rebase_to_clock = 0;
}

/* A zero PTS is valid for the first packet of a renderer session. Resets
 * outside renderer initialization retain the previous shared-clock rebase. */
static int audio_pending_assign_pts_locked(wmp_esplus_packet_t *packet)
{
    if (!s_audio_pending_pts_initialized && s_audio_pending_pts_rebase_to_clock) {
        uint64_t clock_pts_ns = esplus_stream_clock_pts_ns();
        if (clock_pts_ns == 0)
            return 0;
        s_audio_pending_rebase_pts_ns = clock_pts_ns;
        s_audio_pending_pts_initialized = 1;
        s_audio_pending_pts_rebase_to_clock = 0;
    }

    if (packet->pts_ns == 0) {
        if (s_audio_pending_pts_initialized)
            packet->pts_ns = s_audio_pending_rebase_pts_ns;
    } else if (s_audio_pending_pts_initialized &&
               packet->pts_ns < s_audio_pending_rebase_pts_ns) {
        packet->pts_ns = s_audio_pending_rebase_pts_ns;
    }
    return 1;
}

/* Called with the audio lifecycle producer reference held. */
static void audio_submit_or_queue(const wmp_esplus_packet_t *packet,
                                  uint32_t codec)
{
    unsigned attempts = 0;
    int current_available = 0;
    wmp_esplus_submit_result_t result;
    wmp_esplus_packet_t candidate;

    if (!packet || !packet->data || packet->size == 0) return;
    audio_sync_diagnostic_snapshot_t sync_snapshot;
    int sync_report = 0;
    int sync_admit = 1;
    pthread_mutex_lock(&s_audio_pending_lock);
    if (esplus_session_active() &&
        (s_audio_sync_diag.policy_enabled || s_audio_sync_diag.diagnostics_enabled))
        sync_admit = audio_sync_update_locked(packet->duration_ns,
            opus_monotonic_ns(), &sync_snapshot, &sync_report);

    while (s_audio_pending_head && attempts < AUDIO_PENDING_RETRY_BUDGET) {
        audio_pending_packet_t *head = s_audio_pending_head;
        candidate = head->packet;
        if (!audio_pending_assign_pts_locked(&candidate))
            break;

        result = esplus_submit(&candidate);
        audio_diag_record_submit_locked(result, 1);
        ++attempts;
        if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS) {
            audio_pending_mark_submitted(&candidate, head->codec);
            audio_pending_pop_locked();
            continue;
        }
        if (result.status == WMP_ESPLUS_SUBMIT_BACKPRESSURE ||
            result.status == WMP_ESPLUS_SUBMIT_NOT_PREPARED)
            break;

        ++s_audio_fifo_diag.queue_dropped;
        ALOG("dropping queued audio packet after permanent submit failure status=%d raw=%d\n",
             (int)result.status, result.raw_status);
        audio_pending_pop_locked();
    }

    if (sync_admit) {
        if (!s_audio_pending_head && attempts < AUDIO_PENDING_RETRY_BUDGET) {
            candidate = *packet;
            if (!audio_pending_assign_pts_locked(&candidate)) {
                current_available = audio_pending_enqueue_locked(&candidate, codec) == 0;
            } else {
                result = esplus_submit(&candidate);
                audio_diag_record_submit_locked(result, 0);
                if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS) {
                    audio_pending_mark_submitted(&candidate, codec);
                    current_available = 1;
                } else if (result.status == WMP_ESPLUS_SUBMIT_BACKPRESSURE ||
                           result.status == WMP_ESPLUS_SUBMIT_NOT_PREPARED) {
                    current_available = audio_pending_enqueue_locked(&candidate, codec) == 0;
                } else {
                    ++s_audio_fifo_diag.queue_dropped;
                    ALOG("audio submit failed status=%d raw=%d\n",
                         (int)result.status, result.raw_status);
                }
            }
        } else {
            candidate = *packet;
            (void)audio_pending_assign_pts_locked(&candidate);
            current_available = audio_pending_enqueue_locked(&candidate, codec) == 0;
        }
    } else {
        ++s_audio_fifo_diag.audio_sync_policy_rejected;
    }

    pthread_mutex_unlock(&s_audio_pending_lock);
    if (sync_report) {
        int32_t video_depth = __atomic_load_n(&esplus_stats.depth_ms, __ATOMIC_RELAXED);
        int32_t audio_depth = __atomic_load_n(&esplus_stats.audio_depth_ms, __ATOMIC_RELAXED);
        int32_t audio_depth_aligned = __atomic_load_n(&esplus_stats.audio_depth_aligned_ms, __ATOMIC_RELAXED);
        (void)video_depth; (void)audio_depth; (void)audio_depth_aligned;
        MLT_DIAG("audio_sync sample elapsed_ms=%llu estimated_end_ms=%llu ahead_ms=%llu video_depth_ms=%d audio_depth_ms=%d audio_depth_aligned_ms=%d packets=%llu hypothetical_accepted=%llu hypothetical_drops=%llu policy_accepted=%llu policy_dropped=%llu max_ahead_ms=%llu margin_ms=100 policy_enabled=%d",
            (unsigned long long)sync_snapshot.elapsed_ms,
            (unsigned long long)sync_snapshot.estimated_end_ms,
            (unsigned long long)sync_snapshot.ahead_ms,
            video_depth, audio_depth, audio_depth_aligned,
            (unsigned long long)sync_snapshot.packets,
            (unsigned long long)sync_snapshot.hypothetical_accepted,
            (unsigned long long)sync_snapshot.hypothetical_drops,
            (unsigned long long)sync_snapshot.policy_accepted,
            (unsigned long long)sync_snapshot.policy_dropped,
            (unsigned long long)sync_snapshot.max_ahead_ms,
            s_audio_sync_diag.policy_enabled);
    }
    if (current_available)
        esplus_audio_preroll_record(packet->size, codec);
}

static uint64_t opus_monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void audio_sync_diagnostic_reset(void)
{
    const char *policy = getenv("MLENGINE_AUDIO_SYNC");
    const char *diagnostics = getenv("MLENGINE_AUDIO_SYNC_DIAGNOSTICS");
    pthread_mutex_lock(&s_audio_pending_lock);
    memset(&s_audio_sync_diag, 0, sizeof(s_audio_sync_diag));
    s_audio_sync_diag.policy_enabled =
        policy && policy[0] == '1' && policy[1] == '\0';
    s_audio_sync_diag.diagnostics_enabled =
        diagnostics && diagnostics[0] == '1' && diagnostics[1] == '\0';
    pthread_mutex_unlock(&s_audio_pending_lock);
    MLT_DIAG("audio_sync configured enabled=%d diagnostics=%d margin_ms=100 model=virtual_input_1x",
        s_audio_sync_diag.policy_enabled, s_audio_sync_diag.diagnostics_enabled);
}

void AudEsplus_ActivateSessionAudioSync(void)
{
    int policy_enabled;
    int diagnostics_enabled;
    uint64_t pending_duration_ns = 0;
    uint64_t now_ns = 0;
    audio_pending_packet_t *entry;

    pthread_mutex_lock(&s_audio_pending_lock);
    policy_enabled = s_audio_sync_diag.policy_enabled;
    diagnostics_enabled = s_audio_sync_diag.diagnostics_enabled;
    for (entry = s_audio_pending_head; entry; entry = entry->next) {
        uint64_t duration_ns = entry->packet.duration_ns;
        pending_duration_ns = UINT64_MAX - pending_duration_ns < duration_ns
            ? UINT64_MAX : pending_duration_ns + duration_ns;
    }
    memset(&s_audio_sync_diag, 0, sizeof(s_audio_sync_diag));
    s_audio_sync_diag.policy_enabled = policy_enabled;
    s_audio_sync_diag.diagnostics_enabled = diagnostics_enabled;
    if (pending_duration_ns != 0) {
        now_ns = opus_monotonic_ns();
        s_audio_sync_diag.first_input_ns = now_ns;
        s_audio_sync_diag.last_report_ns = now_ns;
        s_audio_sync_diag.estimated_end_ns = pending_duration_ns;
        s_audio_sync_diag.max_ahead_ns = pending_duration_ns;
    }
    /* audio_submit_or_queue() checks this state under the same mutex. Publish
     * it before releasing the lock so no packet can bypass the freshly reset
     * admission model in the hand-off window. */
    esplus_session_mark_active();
    pthread_mutex_unlock(&s_audio_pending_lock);
    MLT_DIAG("audio_sync session activation: baseline reset after startup seek pending_fifo_ms=%llu",
        (unsigned long long)(pending_duration_ns / 1000000ull));
}

static void audio_sync_diagnostic_begin(void)
{
    uint64_t now_ns;
    if (!esplus_session_active()) return;
    if (!s_audio_sync_diag.policy_enabled &&
        !s_audio_sync_diag.diagnostics_enabled) return;
    now_ns = opus_monotonic_ns();
    pthread_mutex_lock(&s_audio_pending_lock);
    if (s_audio_sync_diag.first_input_ns == 0) {
        s_audio_sync_diag.first_input_ns = now_ns;
        s_audio_sync_diag.last_report_ns = now_ns;
    }
    pthread_mutex_unlock(&s_audio_pending_lock);
}

/* Called with s_audio_pending_lock held. Diagnostics alone are observational;
 * when both modes are enabled, hypothetical and effective decisions coincide. */
static int audio_sync_update_locked(
    uint64_t duration_ns, uint64_t now_ns,
    audio_sync_diagnostic_snapshot_t *snapshot, int *report)
{
    uint64_t elapsed_ns, ahead_ns, base_ns;
    int would_drop, admit;

    if (report) *report = 0;
    if ((!s_audio_sync_diag.policy_enabled &&
         !s_audio_sync_diag.diagnostics_enabled) ||
        s_audio_sync_diag.first_input_ns == 0 || duration_ns == 0)
        return 1;

    elapsed_ns = now_ns >= s_audio_sync_diag.first_input_ns
        ? now_ns - s_audio_sync_diag.first_input_ns : 0;
    ahead_ns = s_audio_sync_diag.estimated_end_ns > elapsed_ns
        ? s_audio_sync_diag.estimated_end_ns - elapsed_ns : 0;
    would_drop = ahead_ns > AUDIO_SYNC_MARGIN_NS;
    admit = !s_audio_sync_diag.policy_enabled || !would_drop;
    ++s_audio_sync_diag.packets;

    if (s_audio_sync_diag.diagnostics_enabled) {
        if (would_drop) ++s_audio_sync_diag.hypothetical_drops;
        else ++s_audio_sync_diag.hypothetical_accepted;
    }
    if (s_audio_sync_diag.policy_enabled) {
        if (would_drop) ++s_audio_sync_diag.policy_dropped;
        else ++s_audio_sync_diag.policy_accepted;
    }

    if (!would_drop) {
        base_ns = s_audio_sync_diag.estimated_end_ns > elapsed_ns
            ? s_audio_sync_diag.estimated_end_ns : elapsed_ns;
        s_audio_sync_diag.estimated_end_ns =
            UINT64_MAX - base_ns < duration_ns ? UINT64_MAX : base_ns + duration_ns;
        ahead_ns = s_audio_sync_diag.estimated_end_ns > elapsed_ns
            ? s_audio_sync_diag.estimated_end_ns - elapsed_ns : 0;
    }
    if (ahead_ns > s_audio_sync_diag.max_ahead_ns)
        s_audio_sync_diag.max_ahead_ns = ahead_ns;

    if (s_audio_sync_diag.diagnostics_enabled && snapshot &&
        s_audio_sync_diag.last_report_ns != 0 &&
        now_ns - s_audio_sync_diag.last_report_ns >= 1000000000ull) {
        s_audio_sync_diag.last_report_ns = now_ns;
        snapshot->elapsed_ms = elapsed_ns / 1000000ull;
        snapshot->estimated_end_ms = s_audio_sync_diag.estimated_end_ns / 1000000ull;
        snapshot->ahead_ms = ahead_ns / 1000000ull;
        snapshot->packets = s_audio_sync_diag.packets;
        snapshot->hypothetical_accepted = s_audio_sync_diag.hypothetical_accepted;
        snapshot->hypothetical_drops = s_audio_sync_diag.hypothetical_drops;
        snapshot->policy_accepted = s_audio_sync_diag.policy_accepted;
        snapshot->policy_dropped = s_audio_sync_diag.policy_dropped;
        snapshot->max_ahead_ms = s_audio_sync_diag.max_ahead_ns / 1000000ull;
        if (report) *report = 1;
    }
    return admit;
}

static void audio_sync_diagnostic_report_final(void)
{
    audio_sync_diagnostic_snapshot_t snapshot;
    int diagnostics_enabled, policy_enabled;
    pthread_mutex_lock(&s_audio_pending_lock);
    diagnostics_enabled = s_audio_sync_diag.diagnostics_enabled;
    policy_enabled = s_audio_sync_diag.policy_enabled;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.packets = s_audio_sync_diag.packets;
    snapshot.hypothetical_accepted = s_audio_sync_diag.hypothetical_accepted;
    snapshot.hypothetical_drops = s_audio_sync_diag.hypothetical_drops;
    snapshot.policy_accepted = s_audio_sync_diag.policy_accepted;
    snapshot.policy_dropped = s_audio_sync_diag.policy_dropped;
    snapshot.max_ahead_ms = s_audio_sync_diag.max_ahead_ns / 1000000ull;
    pthread_mutex_unlock(&s_audio_pending_lock);
    if (diagnostics_enabled || policy_enabled)
        MLT_DIAG("audio_sync final packets=%llu hypothetical_accepted=%llu hypothetical_drops=%llu policy_accepted=%llu policy_dropped=%llu max_ahead_ms=%llu policy_enabled=%d diagnostics_enabled=%d",
            (unsigned long long)snapshot.packets,
            (unsigned long long)snapshot.hypothetical_accepted,
            (unsigned long long)snapshot.hypothetical_drops,
            (unsigned long long)snapshot.policy_accepted,
            (unsigned long long)snapshot.policy_dropped,
            (unsigned long long)snapshot.max_ahead_ms,
            policy_enabled, diagnostics_enabled);
}

static void opus_fallback_decoder_destroy(void)
{
    dolby_pcm_decoder_cleanup();
    s_opus_fallback_available = 0;
}

static void opus_fallback_decoder_init(const POPUS_MULTISTREAM_CONFIGURATION config)
{
    opus_fallback_decoder_destroy();
    if (!config || dolby_pcm_decoder_init_opus(config, s_channel_count) != 0) {
        ALOG("FFmpeg OPUS fallback decoder initialization failed\n");
        return;
    }
    s_opus_fallback_available = 1;
}

int AudEsplus_GetActiveAudioCodec(void)
{
    /* The public overlay/API reports the codec registered on the active player,
     * not the codec tag attached to the most recently submitted packet. */
    return (int)__atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED);
}

/* 0=unknown, 1=hardware/direct, 2=software processing. The candidate is
 * selected during ESPlus registration and changes if OPUS falls back to PCM. */
static void audio_surround_upmix_failure_diagnostic(
    int* failure_code, int* failure_stage, int* failure_av_error)
{
    uint32_t failure_count = 0;
    if (!failure_code || !failure_stage || !failure_av_error) return;
    *failure_code = 0;
    *failure_stage = 0;
    *failure_av_error = 0;

    if (s_dolby_software_active || s_opus_ffmpeg_active) {
        if (dolby_pcm_decoder_get_upmix_failure(failure_code, &failure_count) == 0 &&
            *failure_code != 0) return;
    }
    if (s_opus_eac3_transcoding) {
        if (opus_eac3_transcoder_get_upmix_failure_diagnostic(
                failure_code, failure_stage, failure_av_error) == 0 &&
            *failure_code != 0) return;
        /* Keep the legacy getter as a fallback for older native engines and
         * harnesses that implement only the original code/count ABI. */
        *failure_stage = 0;
        *failure_av_error = 0;
        if (opus_eac3_transcoder_get_upmix_failure(
                failure_code, &failure_count) == 0 && *failure_code != 0) return;
    }
}

static int audio_surround_upmix_failure_code(void)
{
    int failure_code = 0, failure_stage = 0, failure_av_error = 0;
    audio_surround_upmix_failure_diagnostic(
        &failure_code, &failure_stage, &failure_av_error);
    return failure_code;
}

int AudEsplus_GetSurroundUpmixFailureCode(void)
{
    int failure_code;
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    failure_code = audio_surround_upmix_failure_code();
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return failure_code;
}

int AudEsplus_GetSurroundUpmixFailureDiagnostic(
    int* failure_code, int* failure_stage, int* failure_av_error)
{
    if (!failure_code || !failure_stage || !failure_av_error) return -1;
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    audio_surround_upmix_failure_diagnostic(
        failure_code, failure_stage, failure_av_error);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return 0;
}

int AudEsplus_GetSurroundUpmixStatus(void)
{
    int status = 0;
    int requested_channels;
    int route_available;
    int audio_accepting;
    int failure_code;

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    requested_channels = s_requested_channel_count;
    audio_accepting = s_audio_accepting && !s_audio_rebuilding && !s_audio_closing;
    route_available = audio_accepting && (s_pulseaudio_active || s_dolby_software_active || s_opus_ffmpeg_active ||
        (s_opus_eac3_transcoding && !__atomic_load_n(&s_opus_eac3_failed, __ATOMIC_ACQUIRE)));
    failure_code = audio_surround_upmix_failure_code();
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    if (requested_channels <= 2) return 0;
    status |= 1; /* Visible for every multichannel stream. */
    if (audio_accepting && route_available && failure_code == 0) status |= 2;
    if (failure_code == 0 && __atomic_load_n(&s_surround_upmix_enabled, __ATOMIC_ACQUIRE)) status |= 4;
    if (__atomic_load_n(&s_surround_upmix_request_id, __ATOMIC_ACQUIRE) != 0) status |= 8;
    if (failure_code != 0) status |= 16;
    return status;
}

static void audio_surround_upmix_complete(uint64_t request_id, int success)
{
    uint64_t expected = request_id;
    int enabled;
    int failure_code;
    if (request_id == 0 || request_id == UINT64_MAX) return;
    if (!__atomic_compare_exchange_n(&s_surround_upmix_request_id, &expected,
            0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    enabled = __atomic_load_n(&s_surround_upmix_requested, __ATOMIC_ACQUIRE);
    /* Re-read after claiming the request. FAILED published during processing
     * therefore resolves the pending request unsuccessfully. */
    failure_code = audio_surround_upmix_failure_code();
    success = ml_audio_surround_upmix_completion_success(success, failure_code);
    if (failure_code != 0) {
        enabled = 0;
        __atomic_store_n(&s_surround_upmix_enabled, 0, __ATOMIC_RELEASE);
    } else if (success) {
        __atomic_store_n(&s_surround_upmix_enabled, enabled, __ATOMIC_RELEASE);
    } else {
        int previous = __atomic_load_n(&s_surround_upmix_previous_enabled, __ATOMIC_ACQUIRE);
        if (s_pulseaudio_active || s_dolby_software_active || s_opus_ffmpeg_active) dolby_pcm_decoder_set_upmix_enabled(previous);
        if (s_opus_eac3_transcoding) opus_eac3_transcoder_set_upmix_enabled(previous);
    }
    ml_engine_notify_surround_upmix_applied(request_id, enabled, success);
}

int AudEsplus_SetSurroundUpmixEnabled(int enabled, uint64_t request_id)
{
    uint64_t expected = 0;
    int previous;
    int route_available;

    if (request_id == 0) return 0;
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    route_available = s_audio_accepting && !s_audio_rebuilding && !s_audio_closing &&
        s_requested_channel_count > 2 && audio_surround_upmix_failure_code() == 0 &&
        (s_pulseaudio_active || s_dolby_software_active || s_opus_ffmpeg_active || (s_opus_eac3_transcoding && !__atomic_load_n(&s_opus_eac3_failed, __ATOMIC_ACQUIRE)));
    if (!route_available ||
        !__atomic_compare_exchange_n(&s_surround_upmix_request_id, &expected,
            UINT64_MAX, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }

    previous = __atomic_load_n(&s_surround_upmix_enabled, __ATOMIC_ACQUIRE);
    __atomic_store_n(&s_surround_upmix_previous_enabled, previous, __ATOMIC_RELEASE);
    __atomic_store_n(&s_surround_upmix_requested, enabled != 0, __ATOMIC_RELEASE);

    if ((s_pulseaudio_active || s_dolby_software_active || s_opus_ffmpeg_active) &&
        dolby_pcm_decoder_set_upmix_enabled(enabled != 0) != 0) {
        __atomic_store_n(&s_surround_upmix_request_id, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    if (s_opus_eac3_transcoding &&
        opus_eac3_transcoder_set_upmix_enabled(enabled != 0) != 0) {
        if (s_pulseaudio_active || s_dolby_software_active || s_opus_ffmpeg_active) dolby_pcm_decoder_set_upmix_enabled(previous);
        __atomic_store_n(&s_surround_upmix_request_id, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }

    __atomic_store_n(&s_surround_upmix_request_id, request_id, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return 1;
}

int AudEsplus_GetAudioProcessingRoute(void)
{
    int candidate = __atomic_load_n(&s_audio_codec_candidate, __ATOMIC_ACQUIRE);
    if (candidate >= 1 && candidate <= 3) return 1;
    if (candidate == 4 || candidate == 5) return 2;
    return 0;
}

int AudEsplus_BeginAudioRebuild(void)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_closing || s_audio_rebuilding || s_audio_catchup_paused) {
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    s_audio_accepting = 0;
    s_audio_rebuilding = 1;
    /*
     * OPUS recovery closes the current player (+1 generation) and binds the
     * replacement player (+1 generation) before readiness can reopen audio.
     * Capture that exact replacement generation now; never derive the target
     * from the generation observed later by a readiness callback.
     */
    s_audio_rebuild_target_generation = esplus_player_generation() + 2u;
    while (s_audio_active_producers != 0 && !s_audio_closing)
        pthread_cond_wait(&s_audio_lifecycle_cond, &s_audio_lifecycle_lock);
    if (s_audio_closing) {
        s_audio_rebuilding = 0;
        s_audio_rebuild_target_generation = 0;
        pthread_cond_broadcast(&s_audio_lifecycle_cond);
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    audio_pending_clear("audio_rebuild", 1);
    return 1;
}

int AudEsplus_BeginCatchupSeek(void)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_closing || s_audio_rebuilding || s_audio_catchup_paused) {
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }

    s_audio_catchup_paused = 1;
    s_audio_catchup_was_accepting = s_audio_accepting;
    s_audio_accepting = 0;
    while (s_audio_active_producers != 0 && !s_audio_closing)
        pthread_cond_wait(&s_audio_lifecycle_cond, &s_audio_lifecycle_lock);

    if (s_audio_closing) {
        s_audio_catchup_paused = 0;
        s_audio_catchup_was_accepting = 0;
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    /* ar_decodePlay() has finished publishing all metadata tokens once the
     * active-producer count reaches zero. Do not hold the lifecycle mutex
     * while the paired metadata callbacks drain. */
    audio_metadata_callbacks_wait_drained();

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_closing || s_audio_rebuilding || !s_audio_catchup_paused) {
        if (s_audio_catchup_paused) {
            s_audio_catchup_paused = 0;
            s_audio_catchup_was_accepting = 0;
        }
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    /* Drop packets queued in the old playback epoch and reset FIFO PTS rebasing. */
    audio_pending_clear("audio_catchup_seek", 1);

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_closing || s_audio_rebuilding || !s_audio_catchup_paused) {
        if (s_audio_catchup_paused) {
            s_audio_catchup_paused = 0;
            s_audio_catchup_was_accepting = 0;
        }
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    return 1;
}

void AudEsplus_EndCatchupSeek(int accepted)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_catchup_paused) {
        if (!s_audio_closing && !s_audio_rebuilding)
            s_audio_accepting = s_audio_catchup_was_accepting;
        s_audio_catchup_paused = 0;
        s_audio_catchup_was_accepting = 0;
        pthread_cond_broadcast(&s_audio_lifecycle_cond);
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    (void)accepted; /* Both outcomes restore the pre-seek admission state. */
}

void AudEsplus_EndAudioRebuild(unsigned generation)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (!s_audio_closing && s_audio_rebuilding &&
        generation == s_audio_rebuild_target_generation &&
        generation == esplus_player_generation()) {
        s_audio_rebuilding = 0;
        s_audio_accepting = 1;
        s_audio_rebuild_target_generation = 0;
        pthread_cond_broadcast(&s_audio_lifecycle_cond);
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
}

/* Consumed once per one-second statistics snapshot by the native host. */
uint32_t AudEsplus_TakeOpusSoftwareDecodeAverageUs(void)
{
    uint64_t window;
    uint32_t packets;

    if (AudEsplus_GetActiveAudioCodec() != 4) {
        __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
        return 0;
    }

    window = __atomic_exchange_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_ACQ_REL);
    packets = (uint32_t)window;
    return packets ? (uint32_t)((window >> 32) / packets) : 0;
}


void AudEsplus_SetAudioPlaybackMode(int mode)
{
    if (mode < ML_ENGINE_AUDIO_PLAYBACK_DIRECT || mode > ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO)
        mode = ML_ENGINE_AUDIO_PLAYBACK_DIRECT;
    if (s_pulseaudio_active) {
        pulseaudio_backend_close();
        s_pulseaudio_active = 0;
    }
    s_audio_playback_mode = mode;
    __atomic_store_n(&s_surround_upmix_enabled, 0, __ATOMIC_RELEASE);
    opus_fallback_decoder_destroy();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    s_opus_fallback_ffmpeg_active = 0;
    s_opus_ffmpeg_active = 0;
    __atomic_store_n(&s_opus_eac3_failed, 0, __ATOMIC_RELEASE);
    s_opus_fallback_failed = 0;
    __atomic_store_n(&s_pulseaudio_failed, 0, __ATOMIC_RELEASE);
}

int AudEsplus_UsesPulseAudio(void)
{
    return s_audio_playback_mode == ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO;
}

static void pulseaudio_renderer_error(int error_code, void *userdata)
{
    char operation[64] = "audio_out_write";
    int native_error = error_code;
    (void)userdata;
    pulseaudio_backend_get_last_error(operation, sizeof(operation), &native_error);
    mldiag_pulseaudio_error(operation, native_error, s_channel_count, s_sample_rate);
    __atomic_store_n(&s_pulseaudio_failed, 1, __ATOMIC_RELEASE);
    ALOG("PulseAudio output failed asynchronously: %s returned %d; terminating stream\n",
         operation, native_error);
    LiReportVideoRendererError();
}

void AudEsplus_SetDolbyPassthroughEnabled(int enabled)
{
    audio_pending_clear("passthrough_setting_change", 1);
    s_dolby_passthrough_enabled = enabled != 0;
    s_dolby = 0;
    s_opus_head_size = 0;
    __atomic_store_n(&s_pulseaudio_failed, 0, __ATOMIC_RELEASE);
    opus_fallback_decoder_destroy();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    __atomic_store_n(&s_opus_eac3_failed, 0, __ATOMIC_RELEASE);
    s_opus_fallback_ffmpeg_active = 0;
    s_opus_ffmpeg_active = 0;
    s_opus_fallback_failed = 0;
    __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_transcode_latency_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_codec_active, 0, __ATOMIC_RELEASE);
}

/* Build the standard OpusHead codec-private data, including the multistream
 * mapping supplied by Moonlight Common C for surround layouts. */
static int opus_head_build(const POPUS_MULTISTREAM_CONFIGURATION config)
{
    unsigned i;
    unsigned char family;
    size_t size;

    if (!config || config->sampleRate <= 0 || config->channelCount <= 0 ||
        config->channelCount > AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT ||
        config->samplesPerFrame <= 0 || config->streams <= 0 ||
        config->coupledStreams < 0 || config->coupledStreams > config->streams ||
        config->streams + config->coupledStreams > 255)
        return -1;

    family = config->channelCount <= 2 ? 0 : 1;
    size = family == 0 ? 19u : 21u + (size_t)config->channelCount;
    if (size > sizeof(s_opus_head))
        return -1;

    memset(s_opus_head, 0, sizeof(s_opus_head));
    memcpy(s_opus_head, "OpusHead", 8);
    s_opus_head[8] = 1; /* OpusHead version */
    s_opus_head[9] = (unsigned char)config->channelCount;
    /* pre-skip and output gain are zero; input rate is informational. */
    s_opus_head[12] = (unsigned char)(config->sampleRate & 0xff);
    s_opus_head[13] = (unsigned char)((config->sampleRate >> 8) & 0xff);
    s_opus_head[14] = (unsigned char)((config->sampleRate >> 16) & 0xff);
    s_opus_head[15] = (unsigned char)((config->sampleRate >> 24) & 0xff);
    s_opus_head[18] = family;

    if (family == 0) {
        if ((config->channelCount == 1 &&
             (config->streams != 1 || config->coupledStreams != 0)) ||
            (config->channelCount == 2 &&
             (config->streams != 1 || config->coupledStreams != 1)))
            return -1;
    } else {
        s_opus_head[19] = (unsigned char)config->streams;
        s_opus_head[20] = (unsigned char)config->coupledStreams;
        for (i = 0; i < (unsigned)config->channelCount; ++i)
            s_opus_head[21 + i] = config->mapping[i];
    }

    s_opus_head_size = (uint32_t)size;
    s_sample_rate = config->sampleRate;
    s_channel_count = config->channelCount;
    s_samples_per_frame = config->samplesPerFrame;
    return 0;
}

static int ar_init(int audioConfig, const POPUS_MULTISTREAM_CONFIGURATION config,
                   void *context, int flags)
{
    wmp_esplus_audio_info_t info;
    int result;
    int channel_count = 0;

    (void)context;
    (void)flags;
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_active_producers != 0) {
        s_audio_accepting = 0;
        s_audio_closing = 1;
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        ALOG("audio renderer init rejected while previous producers remain active\n");
        return -1;
    }
    audio_pending_clear("renderer_init", 0);
    audio_diag_reset_session();
    audio_sync_diagnostic_reset();
    s_requested_channel_count = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(audioConfig);
    s_audio_accepting = 1;
    s_audio_rebuilding = 0;
    s_audio_closing = 0;
    s_audio_catchup_paused = 0;
    s_audio_catchup_was_accepting = 0;
    s_audio_rebuild_target_generation = 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    MLT_DIAG("audio renderer init ENTER audio_config=0x%x", audioConfig);
    if (s_pulseaudio_active) {
        pulseaudio_backend_close();
        s_pulseaudio_active = 0;
    }
    __atomic_store_n(&s_pulseaudio_failed, 0, __ATOMIC_RELEASE);
    s_opus_head_size = 0;
    opus_fallback_decoder_destroy();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    __atomic_store_n(&s_opus_eac3_failed, 0, __ATOMIC_RELEASE);
    s_opus_fallback_ffmpeg_active = 0;
    s_opus_ffmpeg_active = 0;
    s_opus_fallback_failed = 0;
    __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_codec_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.audio_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_bytes_received, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_transcode_latency_us, 0, __ATOMIC_RELAXED);

    s_dolby = LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated();
    s_dolby_mime = LiIsEac3AudioNegotiated()
        ? WMP_ESPLUS_AUDIO_MIME_EAC3 : WMP_ESPLUS_AUDIO_MIME_AC3;
    __atomic_store_n(&esplus_stats.audio_input_codec,
        s_dolby ? (s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? 3u : 2u) : 1u,
        __ATOMIC_RELAXED);
    MLT_DIAG("audio renderer negotiated dolby=%d eac3=%d passthrough=%d", s_dolby,
             LiIsEac3AudioNegotiated(), s_dolby_passthrough_enabled);

    if (s_dolby) {
        channel_count = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(audioConfig);
        if (channel_count <= 0 ||
            channel_count > AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT) {
            MLT("Dolby audio init failed: invalid channel count %d", channel_count);
            if (s_audio_playback_mode != ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO)
                esplus_audio_registration_complete(0);
            return -1;
        }
        s_sample_rate = DOLBY_SAMPLE_RATE;
        s_channel_count = channel_count;
        s_samples_per_frame = 1536;
    } else if (opus_head_build(config) != 0) {
        ALOG("invalid Opus multistream configuration\n");
        MLT("native Opus configuration rejected");
        if (s_audio_playback_mode != ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO)
            esplus_audio_registration_complete(0);
        return -1;
    }

    /* Native PulseAudio mode decodes whichever codec the host negotiated to
     * PCM and deliberately omits an audio track from ESPlus. */
    if (s_audio_playback_mode == ML_ENGINE_AUDIO_PLAYBACK_PULSEAUDIO) {
        int decoder_result;
        if (s_dolby) {
            decoder_result = dolby_pcm_decoder_init_pulseaudio(
                LiIsEac3AudioNegotiated(), s_channel_count, s_sample_rate);
        } else {
            decoder_result = dolby_pcm_decoder_init_pulseaudio_opus(
                config, s_channel_count, s_sample_rate);
        }
        if (decoder_result != 0) {
            ALOG("FFmpeg native PCM decoder initialization failed (channels=%d rate=%d)\n",
                 s_channel_count, s_sample_rate);
            mldiag_pulseaudio_error("ffmpeg_decoder_init", decoder_result,
                                    s_channel_count, s_sample_rate);
            pthread_mutex_lock(&s_audio_lifecycle_lock);
            s_audio_accepting = 0;
            s_audio_closing = 1;
            pthread_cond_broadcast(&s_audio_lifecycle_cond);
            pthread_mutex_unlock(&s_audio_lifecycle_lock);
            return -1;
        }
        if (pulseaudio_backend_open(s_sample_rate, s_channel_count,
                                    pulseaudio_renderer_error, NULL) != 0) {
            char pulse_operation[64] = "unknown";
            int pulse_error = -1;
            pulseaudio_backend_get_last_error(pulse_operation, sizeof(pulse_operation),
                                              &pulse_error);
            ALOG("PulseAudio output initialization failed: %s returned %d (%d channels at %d Hz); no fallback is permitted\n",
                 pulse_operation, pulse_error, s_channel_count, s_sample_rate);
            mldiag_pulseaudio_error(pulse_operation, pulse_error,
                                    s_channel_count, s_sample_rate);
            dolby_pcm_decoder_cleanup();
            pthread_mutex_lock(&s_audio_lifecycle_lock);
            s_audio_accepting = 0;
            s_audio_closing = 1;
            pthread_cond_broadcast(&s_audio_lifecycle_cond);
            pthread_mutex_unlock(&s_audio_lifecycle_lock);
            return -1;
        }
        s_pulseaudio_active = 1;
        __atomic_store_n(&s_pulseaudio_failed, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_audio_codec_candidate, 4, __ATOMIC_RELEASE);
        __atomic_store_n(&s_audio_codec_active, 4, __ATOMIC_RELEASE);
        __atomic_store_n(&esplus_stats.audio_codec, 4u, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_channels, (uint32_t)s_channel_count, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_sample_rate, (uint32_t)s_sample_rate, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_input_channels, (uint32_t)s_channel_count, __ATOMIC_RELAXED);
        esplus_audio_registration_complete(1);
        ALOG("native PulseAudio route active: %s -> PCM S16LE, %d channels at %d Hz; ESPlus audio omitted\n",
             s_dolby ? (LiIsEac3AudioNegotiated() ? "E-AC-3" : "AC-3") : "OPUS",
             s_channel_count, s_sample_rate);
        return 0;
    }

    /* Processed mode decodes whichever codec the host negotiated to PCM. */
    if (s_audio_playback_mode == ML_ENGINE_AUDIO_PLAYBACK_MOONLIGHT_PCM) {
        if (s_dolby) {
            if (dolby_pcm_decoder_init(LiIsEac3AudioNegotiated(), s_channel_count) != 0) {
                ALOG("FFmpeg Dolby-to-PCM decoder initialization failed\n");
                esplus_audio_registration_complete(0);
                return -1;
            }
            s_dolby_software_active = 1;
        } else {
            if (dolby_pcm_decoder_init_opus(config, s_channel_count) != 0) {
                ALOG("FFmpeg Opus-to-PCM decoder initialization failed\n");
                esplus_audio_registration_complete(0);
                return -1;
            }
            s_opus_ffmpeg_active = 1;
        }
    }

    /* Direct mode must still deliver Dolby when the host falls back to Opus.
     * Never silently register Opus as the output while Dolby was requested. */
    if (s_audio_playback_mode == ML_ENGINE_AUDIO_PLAYBACK_DIRECT &&
        !s_dolby && s_dolby_passthrough_enabled) {
        if (opus_eac3_transcoder_init(config, s_channel_count) != 0) {
            ALOG("Cannot adapt the host Opus fallback to E-AC-3 for %d channels; refusing an Opus output while Dolby is requested\n",
                 s_channel_count);
            esplus_audio_registration_complete(0);
            return -1;
        }
        s_opus_eac3_transcoding = 1;
        MLT("OPUS -> E-AC-3 fallback selected: %d channels", s_channel_count);
    }

    MLT_DIAG("audio renderer calling esplus_create_open");
    if (!esplus_create_open()) {
        ALOG("ESPlus player unavailable during audio init\n");
        opus_eac3_transcoder_cleanup();
        s_opus_eac3_transcoding = 0;
        esplus_audio_registration_complete(0);
        return -1;
    }

    MLT_DIAG("audio renderer esplus_create_open RETURN player_ready=1");
    memset(&info, 0, sizeof(info));
    if (s_dolby_software_active || s_opus_ffmpeg_active || s_opus_fallback_ffmpeg_active) {
        info.mime_type = WMP_ESPLUS_AUDIO_MIME_PCM_S16LE;
        info.channels = (uint32_t)s_channel_count;
        info.sample_rate = 48000;
    } else if (s_dolby) {
        info.mime_type = s_dolby_mime;
        info.channels = (uint32_t)channel_count;
        info.sample_rate = DOLBY_SAMPLE_RATE;
    } else if (s_opus_eac3_transcoding) {
        info.mime_type = WMP_ESPLUS_AUDIO_MIME_EAC3;
        info.bitrate = 640000;
        info.channels = (uint32_t)s_channel_count;
        info.sample_rate = DOLBY_SAMPLE_RATE;
    } else {
        info.codec_data = s_opus_head;
        info.codec_data_size = s_opus_head_size;
        info.mime_type = WMP_ESPLUS_AUDIO_MIME_OPUS;
        info.channels = (uint32_t)s_channel_count;
        info.sample_rate = (uint32_t)s_sample_rate;
    }

    MLT_DIAG("audio renderer calling esplus_set_audio_info mime=%d channels=%u rate=%u codec_data_size=%u",
             (int)info.mime_type, info.channels, info.sample_rate, info.codec_data_size);
    result = esplus_set_audio_info(&info);
    MLT_DIAG("audio renderer esplus_set_audio_info RETURN result=%d", result);
    MLT("audio stream registration %s -> %d",
        s_dolby
            ? (s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? "eac3" : "ac3")
            : (s_opus_eac3_transcoding ? "opus->eac3" : "opus"),
        result);
    if (result != 0 && s_opus_eac3_transcoding) {
        ALOG("ESPlus rejected E-AC-3 registration; refusing to fall back to OPUS because Dolby output was requested\n");
        opus_eac3_transcoder_cleanup();
        s_opus_eac3_transcoding = 0;
        esplus_audio_registration_complete(0);
        return -1;
    }
    if (result != 0) {
        ALOG("ESPlus audio stream registration failed: %d\n", result);
        opus_eac3_transcoder_cleanup();
        s_opus_eac3_transcoding = 0;
        esplus_audio_registration_complete(0);
        return -1;
    }

    if (!s_dolby && !s_opus_eac3_transcoding && !s_opus_ffmpeg_active && !s_opus_fallback_available)
        opus_fallback_decoder_init(config);

    __atomic_store_n(&s_audio_codec_candidate,
        (s_dolby_software_active || s_opus_ffmpeg_active || s_opus_fallback_ffmpeg_active) ? 4 :
            (s_dolby ? (s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? 3 : 2)
                     : (s_opus_eac3_transcoding ? 5 : 1)),
        __ATOMIC_RELEASE);
    /* esplus_set_audio_info publishes the exact accepted sample rate. */
    if (s_opus_eac3_transcoding)
        __atomic_store_n(&esplus_stats.audio_input_channels, (uint32_t)s_channel_count, __ATOMIC_RELAXED);

    /* This is the lifecycle barrier: prepare_async cannot run before this. */
    MLT_DIAG("audio renderer audio_registration_complete ENTER success=1");
    esplus_audio_registration_complete(1);
    MLT_DIAG("audio renderer audio_registration_complete RETURN");

    if (s_dolby_software_active)
        ALOG("registered Dolby-to-PCM output: %d channels at 48 kHz\n", s_channel_count);
    else if (s_opus_ffmpeg_active)
        ALOG("registered FFmpeg Opus-to-PCM output: %d channels at 48 kHz\n", s_channel_count);
    else if (s_opus_fallback_ffmpeg_active)
        ALOG("registered FFmpeg OPUS-to-PCM fallback output: %d channels at %d Hz\n", s_channel_count, s_sample_rate);
    else if (s_dolby)
        ALOG("registered %s passthrough: %d channels at %u Hz\n",
             s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? "E-AC-3" : "AC-3",
             channel_count, DOLBY_SAMPLE_RATE);
    else if (s_opus_eac3_transcoding)
        ALOG("registered E-AC-3 software output from OPUS: %d channels at 48 kHz\n",
             s_channel_count);
    else
        ALOG("registered native Opus: %d Hz, %d channels, %d samples/frame\n",
             s_sample_rate, s_channel_count, s_samples_per_frame);
    return 0;
}

static void ar_start(void) {}

static void ar_stop(void)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 0;
    s_audio_rebuilding = 0;
    s_audio_rebuild_target_generation = 0;
    s_audio_closing = 1;
    pthread_cond_broadcast(&s_audio_lifecycle_cond);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
}

static void ar_cleanup(void)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 0;
    s_audio_rebuilding = 0;
    s_audio_rebuild_target_generation = 0;
    s_audio_closing = 1;
    pthread_cond_broadcast(&s_audio_lifecycle_cond);
    while (s_audio_active_producers != 0)
        pthread_cond_wait(&s_audio_lifecycle_cond, &s_audio_lifecycle_lock);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    /* The legacy callback hands off a pending token to the immediately
     * following metadata callback. Drain it with a dedicated condition. */
    audio_metadata_callbacks_wait_drained();
    audio_diag_report(1);
    audio_sync_diagnostic_report_final();
    audio_pending_clear("renderer_cleanup", 0);
    if (s_pulseaudio_active) {
        pulseaudio_backend_close();
        s_pulseaudio_active = 0;
    }
    audio_surround_upmix_complete(
        __atomic_load_n(&s_surround_upmix_request_id, __ATOMIC_ACQUIRE), 0);
    __atomic_store_n(&s_surround_upmix_enabled, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_surround_upmix_requested, 0, __ATOMIC_RELEASE);

    s_dolby = 0;
    s_opus_head_size = 0;
    __atomic_store_n(&s_pulseaudio_failed, 0, __ATOMIC_RELEASE);
    opus_fallback_decoder_destroy();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    __atomic_store_n(&s_opus_eac3_failed, 0, __ATOMIC_RELEASE);
    s_opus_fallback_ffmpeg_active = 0;
    s_opus_ffmpeg_active = 0;
    s_opus_fallback_failed = 0;
    __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_codec_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.audio_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_transcode_latency_us, 0, __ATOMIC_RELAXED);
}

static void ar_decodePlay(char *data, int len)
{
    wmp_esplus_packet_t packet;
    uint64_t duration_ns;
    uint64_t upmix_request_id;

    audio_metadata_callback_pending_set(0);
    if (!data || len <= 0) return;

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (!s_audio_accepting || s_audio_rebuilding || s_audio_closing) {
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return;
    }
    ++s_audio_active_producers;
    audio_metadata_callback_pending_set(1);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    upmix_request_id = __atomic_load_n(&s_surround_upmix_request_id, __ATOMIC_ACQUIRE);

    audio_diag_record_input((uint32_t)len);
    if (!s_pulseaudio_active)
        audio_sync_diagnostic_begin();
    if (s_opus_fallback_failed) goto producer_done;

    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&esplus_stats.audio_bytes_received, (uint64_t)len, __ATOMIC_RELAXED);

    if (s_pulseaudio_active) {
        const int16_t *pcm = NULL;
        int samples = 0;
        int decode_result;
        if (__atomic_load_n(&s_pulseaudio_failed, __ATOMIC_ACQUIRE))
            goto producer_done;
        decode_result = dolby_pcm_decoder_process((const uint8_t *)data, len,
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE),
            &pcm, &samples);
        if (decode_result != 0) {
            audio_surround_upmix_complete(upmix_request_id, 0);
            __atomic_store_n(&s_pulseaudio_failed, 1, __ATOMIC_RELEASE);
            mldiag_pulseaudio_error("ffmpeg_decode", decode_result,
                                    s_channel_count, s_sample_rate);
            ALOG("FFmpeg native PCM decode failed; terminating stream without fallback\n");
            LiReportVideoRendererError();
            goto producer_done;
        }
        audio_surround_upmix_complete(upmix_request_id, 1);
        if (samples > 0 && pcm != NULL &&
            pulseaudio_backend_write(pcm, samples) != 0) {
            __atomic_store_n(&s_pulseaudio_failed, 1, __ATOMIC_RELEASE);
            mldiag_pulseaudio_error("audio_queue_write", -1,
                                    s_channel_count, s_sample_rate);
            ALOG("PulseAudio PCM queue rejected data; terminating stream without fallback\n");
            LiReportVideoRendererError();
            goto producer_done;
        }
        if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
            __atomic_store_n(&esplus_stats.audio_transcode_latency_us,
                dolby_pcm_decoder_average_latency_us(), __ATOMIC_RELAXED);
        goto producer_done;
    }

    if (!s_dolby && !s_opus_eac3_transcoding && !s_opus_fallback_ffmpeg_active && !s_opus_ffmpeg_active && esplus_opus_fallback_ready()) {
        if (!s_opus_fallback_available) {
            if (!s_opus_fallback_failed) {
                s_opus_fallback_failed = 1;
                ALOG("OPUS rejected by ESPlus and FFmpeg fallback is unavailable\n");
                LiReportVideoRendererError();
            }
            goto producer_done;
        }

        /* The ESPlus recovery worker has already rebuilt and registered the
         * new player with PCM. Switch to software here, outside the native
         * ESPlus callback and without performing teardown on this packet path. */
        /* Discard compressed packets belonging to the rejected player before PCM takes over. */
        audio_pending_clear("opus_to_pcm_fallback", 1);
        s_opus_fallback_ffmpeg_active = 1;
        __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s_audio_codec_candidate, 4, __ATOMIC_RELEASE);
        __atomic_store_n(&s_audio_codec_active, 4, __ATOMIC_RELEASE);
        __atomic_store_n(&esplus_stats.audio_sample_rate, 48000u, __ATOMIC_RELAXED);
        ALOG("OPUS fallback active: FFmpeg -> PCM_S16LE (%d channels, 48 kHz)\n",
             s_channel_count);
    }

    if (s_dolby_software_active || s_opus_ffmpeg_active || s_opus_fallback_ffmpeg_active) {
        const int16_t *pcm = NULL;
        int samples = 0;
        int measure_opus_fallback = s_opus_fallback_ffmpeg_active &&
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE);
        uint64_t decode_start_ns = measure_opus_fallback ? opus_monotonic_ns() : 0;
        int decode_result = dolby_pcm_decoder_process((const uint8_t *)data, len,
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE), &pcm, &samples);
        uint64_t decode_end_ns = measure_opus_fallback ? opus_monotonic_ns() : 0;
        if (decode_result != 0) {
            audio_surround_upmix_complete(upmix_request_id, 0);
            ALOG("%s packet decode failed\n", (s_opus_ffmpeg_active || s_opus_fallback_ffmpeg_active) ? "FFmpeg Opus-to-PCM" : "FFmpeg Dolby-to-PCM");
            LiReportVideoRendererError();
            goto producer_done;
        }
        audio_surround_upmix_complete(upmix_request_id, 1);
        if (samples <= 0 || pcm == NULL) goto producer_done;
        if (decode_start_ns != 0 && decode_end_ns >= decode_start_ns) {
            uint64_t elapsed_us = (decode_end_ns - decode_start_ns + 500ull) / 1000ull;
            if (elapsed_us > UINT32_MAX) elapsed_us = UINT32_MAX;
            __atomic_fetch_add(&esplus_stats.opus_decode_window,
                               (elapsed_us << 32) | 1ull, __ATOMIC_RELAXED);
        }
        memset(&packet, 0, sizeof(packet));
        packet.type = WMP_ESPLUS_STREAM_AUDIO;
        packet.data = pcm;
        packet.size = (uint32_t)((size_t)samples * (size_t)s_channel_count * sizeof(*pcm));
        packet.duration_ns = (uint64_t)samples * 1000000000ull / 48000ull;
        packet.pts_ns = 0; /* Assigned in FIFO order from accepted packet durations. */
        if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
            __atomic_store_n(&esplus_stats.audio_transcode_latency_us,
                dolby_pcm_decoder_average_latency_us(), __ATOMIC_RELAXED);
        audio_submit_or_queue(&packet, 4);
        goto producer_done;
    }

    if (s_opus_eac3_transcoding) {
        const uint8_t *encoded_data[8];
        int encoded_sizes[8];
        int encoded_count = 0;
        int frame_samples;
        int i;
        int collect_transcode_stats =
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&s_opus_eac3_failed, __ATOMIC_ACQUIRE)) goto producer_done;
        if (opus_eac3_transcoder_process((const uint8_t *)data, len,
                collect_transcode_stats, encoded_data, encoded_sizes, 8, &encoded_count) != 0) {
            audio_surround_upmix_complete(upmix_request_id, 0);
            __atomic_store_n(&s_opus_eac3_failed, 1, __ATOMIC_RELEASE);
            ALOG("FFmpeg OPUS -> E-AC-3 transcode failed; terminating the audio renderer\n");
            LiReportVideoRendererError();
            goto producer_done;
        }
        frame_samples = opus_eac3_transcoder_frame_samples();
        if (frame_samples <= 0) {
            audio_surround_upmix_complete(upmix_request_id, 0);
            __atomic_store_n(&s_opus_eac3_failed, 1, __ATOMIC_RELEASE);
            ALOG("FFmpeg E-AC-3 encoder returned an invalid frame size\n");
            LiReportVideoRendererError();
            goto producer_done;
        }
        audio_surround_upmix_complete(upmix_request_id, 1);
        if (collect_transcode_stats &&
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
            __atomic_store_n(&esplus_stats.audio_transcode_latency_us,
                opus_eac3_transcoder_average_latency_us(), __ATOMIC_RELAXED);
        for (i = 0; i < encoded_count; ++i) {
            memset(&packet, 0, sizeof(packet));
            packet.type = WMP_ESPLUS_STREAM_AUDIO;
            packet.data = encoded_data[i];
            packet.size = (uint32_t)encoded_sizes[i];
            packet.duration_ns = (uint64_t)frame_samples * 1000000000ull / DOLBY_SAMPLE_RATE;
            packet.pts_ns = 0; /* Assigned in FIFO order from accepted packet durations. */
            audio_submit_or_queue(&packet, 5);
        }
        goto producer_done;
    }


    duration_ns = s_dolby
        ? 32000000ull
        : (uint64_t)s_samples_per_frame * 1000000000ull /
          (uint64_t)(s_sample_rate > 0 ? s_sample_rate : 48000);
    memset(&packet, 0, sizeof(packet));
    packet.type = WMP_ESPLUS_STREAM_AUDIO;
    packet.data = data; /* original negotiated compressed packet; no PCM stage */
    packet.size = (uint32_t)len;
    packet.duration_ns = duration_ns;
    packet.pts_ns = 0; /* Assigned in FIFO order from accepted packet durations. */
    audio_submit_or_queue(&packet,
        (uint32_t)__atomic_load_n(&s_audio_codec_candidate, __ATOMIC_ACQUIRE));
producer_done:
    audio_diag_report(0);
    if (audio_metadata_callback_pending_get())
        __atomic_fetch_add(&s_audio_metadata_callbacks_pending, 1ull, __ATOMIC_RELEASE);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    --s_audio_active_producers;
    if (s_audio_active_producers == 0)
        pthread_cond_broadcast(&s_audio_lifecycle_cond);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
}

/* The metadata callback completes the legacy callback's per-thread token
 * handoff and forwards metadata to an optional diagnostic observer. */
static void ar_decodePlayWithMetadata(char *data, int len,
                                      const AUDIO_SAMPLE_METADATA *metadata)
{
    int pending = audio_metadata_callback_pending_get();
    audio_sample_metadata_observer_t observer;

    /* Keep the token outstanding until both ESPlus bookkeeping and the
     * diagnostic observer have completed. */
    observer = __atomic_load_n(&s_audio_metadata_observer, __ATOMIC_ACQUIRE);
    if (observer)
        observer(data, len, metadata);

    if (pending) {
        uint64_t previous;
        audio_metadata_callback_pending_set(0);
        pthread_mutex_lock(&s_audio_metadata_drain_lock);
        previous = __atomic_fetch_sub(&s_audio_metadata_callbacks_pending, 1ull,
                                      __ATOMIC_ACQ_REL);
        if (previous == 1)
            pthread_cond_broadcast(&s_audio_metadata_drain_cond);
        pthread_mutex_unlock(&s_audio_metadata_drain_lock);
    }
}

void AudEsplus_FillCallbacks(PAUDIO_RENDERER_CALLBACKS callbacks)
{
    LiInitializeAudioCallbacks(callbacks);
    callbacks->init = ar_init;
    callbacks->start = ar_start;
    callbacks->stop = ar_stop;
    callbacks->cleanup = ar_cleanup;
    callbacks->decodeAndPlaySample = ar_decodePlay;
    callbacks->decodeAndPlaySampleWithMetadata = ar_decodePlayWithMetadata;
    callbacks->capabilities = CAPABILITY_DIRECT_SUBMIT;
    if (s_dolby_passthrough_enabled)
        callbacks->capabilities |= CAPABILITY_SUPPORTS_AC3_PASSTHROUGH;
}
