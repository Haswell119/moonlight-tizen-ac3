#define _GNU_SOURCE
#include "wmp_esplus_abi.h"

#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/*
 * EngineApi.EsplusApi is a managed mirror of this structure. Keep the ABI
 * shape explicit: 25 opaque function/data pointers followed by the family
 * enum. The managed side independently validates the corresponding offsets
 * and total size before passing its instance to this module.
 */
_Static_assert(offsetof(wmp_esplus_api_t, selected_family) ==
               25u * sizeof(void *),
               "wmp_esplus_api_t pointer field count/order changed");
_Static_assert(sizeof(wmp_esplus_api_t) ==
               ((25u * sizeof(void *) + sizeof(wmp_esplus_family_e) +
                 sizeof(void *) - 1u) / sizeof(void *)) * sizeof(void *),
               "wmp_esplus_api_t size/alignment changed");

static void report_append(char *buffer, size_t capacity, const char *format, ...)
{
    size_t used;
    va_list args;

    if (buffer == NULL || capacity == 0)
        return;
    used = strlen(buffer);
    if (used >= capacity - 1)
        return;
    va_start(args, format);
    (void)vsnprintf(buffer + used, capacity - used, format, args);
    va_end(args);
}


typedef struct { char *buffer; size_t capacity; } build_id_report_t;

static int append_build_id(struct dl_phdr_info *info, size_t size, void *opaque)
{
    build_id_report_t *out = (build_id_report_t *)opaque;
    size_t i;
    (void)size;
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libesplusplayer.so"))
        return 0;
    for (i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        const unsigned char *p, *end;
        if (ph->p_type != PT_NOTE) continue;
        p = (const unsigned char *)(info->dlpi_addr + ph->p_vaddr);
        end = p + ph->p_memsz;
        while (p + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *nh = (const ElfW(Nhdr) *)p;
            size_t namesz = (nh->n_namesz + 3u) & ~3u;
            size_t descsz = (nh->n_descsz + 3u) & ~3u;
            const unsigned char *name = p + sizeof(*nh);
            const unsigned char *desc = name + namesz;
            size_t j;
            if (p + sizeof(*nh) + namesz + descsz > end) break;
            if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz >= 3 &&
                name[0] == 'G' && name[1] == 'N' && name[2] == 'U') {
                report_append(out->buffer, out->capacity, "BUILD_ID: ");
                for (j = 0; j < nh->n_descsz; ++j)
                    report_append(out->buffer, out->capacity, "%02x", desc[j]);
                report_append(out->buffer, out->capacity, "\n");
                return 1;
            }
            p += sizeof(*nh) + namesz + descsz;
        }
    }
    return 0;
}

static void *resolve_symbol(void *library, const char *name)
{
    (void)dlerror();
    return dlsym(library, name);
}

const char *wmp_esplus_probe_result_name(wmp_esplus_probe_result_e result)
{
    switch (result) {
    case WMP_ESPLUS_PROBE_OK: return "symbols_detected";
    case WMP_ESPLUS_PROBE_LIBRARY_MISSING: return "library_missing";
    case WMP_ESPLUS_PROBE_CORE_INCOMPLETE: return "core_symbols_incomplete";
    case WMP_ESPLUS_PROBE_STREAM_API_MISSING: return "stream_api_missing";
    case WMP_ESPLUS_PROBE_AMBIGUOUS: return "abi_ambiguous";
    default: return "unknown";
    }
}

const char *wmp_esplus_family_name(wmp_esplus_family_e family)
{
    switch (family) {
    case WMP_ESPLUS_FAMILY_SET: return "set";
    case WMP_ESPLUS_FAMILY_ADD: return "add";
    default: return "none";
    }
}

wmp_esplus_probe_result_e wmp_esplus_probe(
    wmp_esplus_api_t *api,
    char *report,
    size_t report_capacity)
{
    bool set_pair, add_pair;
    build_id_report_t build_report;

    if (api == NULL)
        return WMP_ESPLUS_PROBE_LIBRARY_MISSING;

    memset(api, 0, sizeof(*api));
    if (report != NULL && report_capacity > 0)
        report[0] = '\0';

    api->library = dlopen("libesplusplayer.so", RTLD_NOW | RTLD_LOCAL);
    if (api->library == NULL) {
        const char *error = dlerror();
        report_append(report, report_capacity, "LIBRARY_LOAD_FAILED: %s\n",
                      error != NULL ? error : "dlopen returned NULL");
        return WMP_ESPLUS_PROBE_LIBRARY_MISSING;
    }

#define RESOLVE(field, symbol) \
    do { \
        api->field = resolve_symbol(api->library, symbol); \
        report_append(report, report_capacity, "%s %s address=%p\n", \
                      api->field != NULL ? "FOUND" : "MISSING", symbol, api->field); \
    } while (0)

    RESOLVE(create, "esplusplayer_create");
    RESOLVE(open, "esplusplayer_open");
    RESOLVE(close, "esplusplayer_close");
    RESOLVE(destroy, "esplusplayer_destroy");
    RESOLVE(prepare_async, "esplusplayer_prepare_async");
    RESOLVE(start, "esplusplayer_start");
    RESOLVE(stop, "esplusplayer_stop");
    RESOLVE(submit_packet, "esplusplayer_submit_packet");
    RESOLVE(submit_eos_packet, "esplusplayer_submit_eos_packet");
    RESOLVE(get_size_of_es_packet, "get_size_of_esplusplayer_es_packet");
    RESOLVE(get_size_of_es_tz_packet, "get_size_of_esplusplayer_es_tz_packet");

    /* Display capabilities are independent of the stream-registration ABI. */
    RESOLVE(set_display_ecore_subsurface, "esplusplayer_set_display_ecore_subsurface");
    RESOLVE(set_ecore_display, "esplusplayer_set_ecore_display");
    RESOLVE(set_display_mode, "esplusplayer_set_display_mode");
    RESOLVE(get_playing_time, "esplusplayer_get_playing_time");
    RESOLVE(seek, "esplusplayer_seek");
    RESOLVE(get_error_string, "esplusplayer_get_error_string");
    RESOLVE(flush, "esplusplayer_flush");
    RESOLVE(set_flush_done_cb, "esplusplayer_set_flush_done_cb");
    RESOLVE(set_low_latency_mode, "esplusplayer_set_low_latency_mode");
    RESOLVE(set_video_stream_info, "esplusplayer_set_video_stream_info");
    RESOLVE(set_audio_stream_info, "esplusplayer_set_audio_stream_info");
    RESOLVE(add_video_stream_info, "esplusplayer_add_video_stream_info");
    RESOLVE(add_audio_stream_info, "esplusplayer_add_audio_stream_info");

#undef RESOLVE

    /*
     * Do not require destroy for the legacy add_* generation: that API may
     * expose a process-global player lifecycle. Function signatures are not
     * validated here; the typed family adapter owns all calls.
     */
    if (api->create == NULL || api->open == NULL || api->close == NULL ||
        api->prepare_async == NULL || api->start == NULL || api->stop == NULL ||
        api->submit_packet == NULL || api->set_ecore_display == NULL) {
        report_append(report, report_capacity,
                      "CORE_API: INCOMPLETE; no ESPlus calls will be made\n");
        return WMP_ESPLUS_PROBE_CORE_INCOMPLETE;
    }

    /*
     * set_ecore_display is exported by both generations in audited builds.
     * Subsurface exports are not a family discriminator either. Select only
     * from the complete, generation-specific stream-info pair.
     */
    set_pair = api->set_video_stream_info != NULL &&
               api->set_audio_stream_info != NULL;
    add_pair = api->add_video_stream_info != NULL &&
               api->add_audio_stream_info != NULL;

    if (set_pair && add_pair) {
        report_append(report, report_capacity,
                      "STREAM_API: both complete SET and ADD pairs exported; refusing to guess\n");
        return WMP_ESPLUS_PROBE_AMBIGUOUS;
    }
    if (set_pair) {
        api->selected_family = WMP_ESPLUS_FAMILY_SET;
    } else if (add_pair) {
        api->selected_family = WMP_ESPLUS_FAMILY_ADD;
    } else {
        report_append(report, report_capacity,
                      "STREAM_API: no complete SET or ADD stream-info pair\n");
        return WMP_ESPLUS_PROBE_STREAM_API_MISSING;
    }

    /*
     * Build ID is read from the loaded libesplusplayer ELF notes, not inferred
     * from a filename or hard-coded firmware version.
     */
    build_report.buffer = report;
    build_report.capacity = report_capacity;
    if (dl_iterate_phdr(append_build_id, &build_report) == 0)
        report_append(report, report_capacity,
                      "BUILD_ID: unavailable (GNU build-id note not found)\n");

    /*
     * Flush and low-latency exports are only part of the newer SET ABI.
     * Never expose them as capabilities on legacy ADD devices.
     */
    if (api->selected_family == WMP_ESPLUS_FAMILY_ADD) {
        api->flush = NULL;
        api->set_flush_done_cb = NULL;
        api->set_low_latency_mode = NULL;
    }

    report_append(report, report_capacity,
                  "OPTIONAL_API: get_playing_time=%s seek=%s flush=%s flush_done_cb=%s low_latency=%s\n",
                  api->get_playing_time ? "available" : "missing",
                  api->seek ? "available" : "missing",
                  api->flush ? "available" : "missing",
                  api->set_flush_done_cb ? "available" : "missing",
                  api->set_low_latency_mode ? "available" : "missing");
    report_append(report, report_capacity,
                  "STREAM_API: %s family symbols detected; ABI NOT validated\n",
                  wmp_esplus_family_name(api->selected_family));
    return WMP_ESPLUS_PROBE_OK;
}

void wmp_esplus_close(wmp_esplus_api_t *api)
{
    if (api == NULL)
        return;
    if (api->library != NULL)
        (void)dlclose(api->library);
    memset(api, 0, sizeof(*api));
}
