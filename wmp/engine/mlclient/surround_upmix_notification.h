#ifndef MOONLIGHT_SURROUND_UPMIX_NOTIFICATION_H
#define MOONLIGHT_SURROUND_UPMIX_NOTIFICATION_H

/* Pure completion gate shared by native audio code and its harness.
 * The caller must acquire the processor FAILED flag before reading its reason. */
static inline int ml_audio_surround_upmix_completion_success(
    int requested_success, int failure_code)
{
    return requested_success != 0 && failure_code == 0;
}

#endif
